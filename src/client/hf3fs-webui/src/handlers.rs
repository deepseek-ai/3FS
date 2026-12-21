use axum::extract::{Form, Path, Query, State};
use axum::response::{Html, IntoResponse, Redirect, Response};
use std::collections::HashMap;
use std::sync::Arc;
use tower_cookies::cookie::SameSite;
use tower_cookies::{Cookie, Cookies};

use crate::components;
use crate::context::{
    build_routing_status, build_simple_context, make_ctx, make_mgmt_ctx, redirect_to,
    routing_status_for, with_cluster_info, WrappedState,
};
use crate::sso::{self, PendingLogin};
use crate::views;

/// Build a query string from the page's query parameters (including `path`).
fn page_query(params: &HashMap<String, String>) -> String {
    url::form_urlencoded::Serializer::new(String::new())
        .extend_pairs(params.iter())
        .finish()
}

/// Redirect a path-input page to the same page on the cluster named by the
/// full mount path, preserving every query parameter (including the path
/// itself, which the target cluster then resolves as one of its own).
fn redirect_to_cluster_page(
    state: &WrappedState,
    cluster_name: &str,
    page: &str,
    params: &HashMap<String, String>,
) -> Redirect {
    let query = page_query(params);
    let target = if query.is_empty() {
        format!("/{cluster_name}/{page}")
    } else {
        format!("/{cluster_name}/{page}?{query}")
    };
    Redirect::to(&components::prefixed(&state.base_path, &target))
}

/// Render the "Cluster Not Found" page for an unknown `{cluster}` path param.
fn cluster_not_found_page(
    ctx: &components::LayoutContext,
    cluster_name: &str,
    base_path: &str,
) -> Html<String> {
    let content = format!(
        r#"<div class="header">
  <h1>Cluster Not Found</h1>
  <div class="meta">Cluster <strong>{}</strong> does not exist. <a href="{}">Manage clusters</a>.</div>
</div>"#,
        components::html_escape(cluster_name),
        components::prefixed(base_path, "/settings"),
    );
    Html(components::layout(ctx, &content))
}

// ---------------------------------------------------------------------------
// Macros to eliminate handler boilerplate for cluster-scoped pages
// ---------------------------------------------------------------------------

/// Macro for cluster-scoped info page handlers.
/// The handler receives `{cluster_name}` from the path.
macro_rules! info_handler {
    ($fn_name:ident, $title:expr, $active:expr, $page_seg:expr, |$ctx:ident, $info:ident, $params:ident| $render:expr) => {
        pub async fn $fn_name(
            State(state): State<Arc<WrappedState>>,
            cookies: Cookies,
            Path(cluster_name): Path<String>,
            Query(params): Query<HashMap<String, String>>,
        ) -> Html<String> {
            let $params = &params;
            with_cluster_info(
                &state,
                &cookies,
                &cluster_name,
                $params,
                $title,
                $active,
                $page_seg,
                |$ctx, $info| $render,
            )
            .await
        }
    };
    ($fn_name:ident, $title:expr, $active:expr, $page_seg:expr, |$ctx:ident, $info:ident| $render:expr) => {
        pub async fn $fn_name(
            State(state): State<Arc<WrappedState>>,
            cookies: Cookies,
            Path(cluster_name): Path<String>,
            Query(params): Query<HashMap<String, String>>,
        ) -> Html<String> {
            with_cluster_info(
                &state,
                &cookies,
                &cluster_name,
                &params,
                $title,
                $active,
                $page_seg,
                |$ctx, $info| $render,
            )
            .await
        }
    };
}

/// Macro for cluster-scoped detail page handlers.
/// The handler receives `(cluster_name, id)` from the path.
macro_rules! detail_handler {
    ($fn_name:ident, $entity:expr, $active:expr, $page_prefix:expr, |$ctx:ident, $info:ident, $id:ident| $render:expr) => {
        pub async fn $fn_name(
            State(state): State<Arc<WrappedState>>,
            cookies: Cookies,
            Path((cluster_name, id)): Path<(String, String)>,
            Query(params): Query<HashMap<String, String>>,
        ) -> Html<String> {
            let page_segment = format!("{}/{id}", $page_prefix);
            let title = format!("{} {id}", $entity);
            let $id = &id;
            with_cluster_info(
                &state,
                &cookies,
                &cluster_name,
                &params,
                &title,
                $active,
                &page_segment,
                |$ctx, $info| $render,
            )
            .await
        }
    };
}

// ---------------------------------------------------------------------------
// Cluster-scoped info page handlers
// ---------------------------------------------------------------------------

// Global dashboard: a summary table for all clusters (prod / test switchable).
pub async fn handle_dashboard_global(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let show_test = params
        .get("view")
        .map(|s| s.as_str() == "test")
        .unwrap_or(false);

    let clusters = state.app.list_clusters().await;
    let cache = state.app.caches.read().await;
    let mut summaries: Vec<views::dashboard::ClusterSummary> = Vec::new();
    let mut syncing_disks: Vec<views::dashboard::SyncingDisk> = Vec::new();
    for cluster in &clusters {
        if cluster.is_test != show_test {
            continue;
        }
        let entry = cache.get(&cluster.name);
        let info = entry.and_then(|e| e.info.as_ref());
        let health = entry.and_then(|e| e.chain_health());
        let usage = entry.map(|e| &e.chunk_engine_usage);
        let space_info = entry.map(|e| &e.space_info);
        summaries.push(views::dashboard::build_summary(
            cluster,
            info,
            health,
            usage,
            space_info,
            entry.and_then(|e| e.meta_config.as_ref()),
        ));
        syncing_disks.extend(views::dashboard::build_syncing_disks(
            cluster, health, usage, space_info,
        ));
    }
    drop(cache);

    let ctx = make_mgmt_ctx(
        "Dashboard",
        "dashboard",
        &rctx.cluster_list,
        "/dashboard",
        &rctx,
        &state.base_path,
        &rctx.default_cluster_prefix,
    );
    Html(views::dashboard::page(
        &ctx,
        &summaries,
        &syncing_disks,
        if show_test { "test" } else { "prod" },
    ))
}

// A bare /{cluster_name} URL now redirects to the global dashboard.
pub async fn handle_cluster_root_redirect(
    State(state): State<Arc<WrappedState>>,
    Path(_name): Path<String>,
) -> Redirect {
    redirect_to(&state, "/dashboard")
}

// Nodes list — needs the cached disk/node criticality index for the new
// "Critical" column and the ?fe_critical=1 filter.
pub async fn handle_nodes(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/nodes", cluster_prefix_owned);

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                "Nodes",
                "nodes",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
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
                        "Nodes",
                        "nodes",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );
                    let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
                    let chunk_engine_usage = entry
                        .map(|e| &e.chunk_engine_usage)
                        .cloned()
                        .unwrap_or_default();
                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::nodes::list_page(
                            &ctx,
                            info,
                            health,
                            &space_info,
                            &chunk_engine_usage,
                            &params,
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "nodes",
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

// Targets list — needs the cached derived chain status for the new
// "Chain Status" column, so it cannot use the generic info_handler! macro.
pub async fn handle_targets(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/targets", cluster_prefix_owned);

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                "Targets",
                "targets",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
                components::prefixed(bp, "/settings"),
            );
            Html(components::layout(&ctx, &content))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);
            let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let ctx = make_ctx(
                        "Targets",
                        "targets",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );
                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::targets::list_page(
                            &ctx,
                            info,
                            health,
                            &space_info,
                            &params,
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "targets",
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

// Target detail — also needs the cached derived chain status for the chain card.
pub async fn handle_target_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, id)): Path<(String, String)>,
    Query(_params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/targets/{}", cluster_prefix_owned, id);
    let title = format!("Target {id}");

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "targets",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
                components::prefixed(bp, "/settings"),
            );
            Html(components::layout(&ctx, &content))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);
            let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let ctx = make_ctx(
                        &title,
                        "targets",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );
                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::targets::detail_page(
                            &ctx,
                            info,
                            health,
                            &space_info,
                            &id,
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "targets",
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

// Chains list — also queries DB for chain-history "changed" indicators.
pub async fn handle_chains(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/chains", cluster_prefix_owned);

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                "Chains",
                "chains",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
                components::prefixed(bp, "/settings"),
            );
            Html(components::layout(&ctx, &content))
        }
        Some(cluster) => {
            // Query DB for changed chain IDs outside the cache read lock.
            let changed_ids = state.app.get_changed_chain_ids(&cluster.name).await;

            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let ctx = make_ctx(
                        "Chains",
                        "chains",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );

                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::chains::list_page(
                            &ctx,
                            info,
                            health,
                            &params,
                            &changed_ids,
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "chains",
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

// Chain detail — also needs history records from the DB.
pub async fn handle_chain_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, id)): Path<(String, String)>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/chains/{}", cluster_prefix_owned, id);
    let title = format!("Chain {id}");

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "chains",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
                components::prefixed(bp, "/settings"),
            );
            Html(components::layout(&ctx, &content))
        }
        Some(cluster) => {
            let chain_id: u32 = id.parse().unwrap_or(0);

            // Parse history pagination offset from query params.
            let history_offset: usize = params
                .get("h_offset")
                .and_then(|s| s.parse().ok())
                .unwrap_or(0);
            const HISTORY_PAGE_SIZE: usize = 10;

            // Fetch chain history from DB (outside cache lock).
            let history = state
                .app
                .get_chain_history(&cluster.name, chain_id, HISTORY_PAGE_SIZE, history_offset)
                .await;
            let history_total = state.app.count_chain_history(&cluster.name, chain_id).await;

            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);
            let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let ctx = make_ctx(
                        &title,
                        "chains",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );

                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::chains::detail_page(
                            &ctx,
                            info,
                            health,
                            &space_info,
                            &id,
                            &params,
                            &history,
                            history_total,
                            history_offset,
                            HISTORY_PAGE_SIZE,
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "chains",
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

info_handler!(
    handle_chain_tables,
    "Chain Tables",
    "chain_tables",
    "chain-tables",
    |ctx, info, params| views::chain_tables::list_page(ctx, info, params)
);
/// Legacy `/chain-lookup` URL. The page was folded into the chain detail
/// page, which now also covers chains missing from routing info, so keep old
/// links working by redirecting to it (or to the chains list without an id).
pub async fn handle_chain_lookup_redirect(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Redirect {
    let cluster_prefix = format!("{}/{}", state.base_path, cluster_name);
    let target = match params
        .get("chain_id")
        .and_then(|value| value.trim().parse::<u32>().ok())
    {
        Some(chain_id) => format!("{cluster_prefix}/chains/{chain_id}"),
        None => format!("{cluster_prefix}/chains"),
    };
    Redirect::to(&target)
}

// ---------------------------------------------------------------------------
// Storage node handlers — need both routing info and space_info cache
// ---------------------------------------------------------------------------

pub async fn handle_storages(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(_params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/storages", cluster_prefix_owned);

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                "Disks",
                "storages",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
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
                    let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
                    let chunk_engine_usage = entry
                        .map(|e| &e.chunk_engine_usage)
                        .cloned()
                        .unwrap_or_default();
                    let qos_config = entry.and_then(|e| e.storage_qos_config.clone());
                    let ctx = make_ctx(
                        "Disks",
                        "storages",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );

                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::storages::list_page(
                            &ctx,
                            info,
                            health,
                            &space_info,
                            &chunk_engine_usage,
                            qos_config.as_ref(),
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "storages",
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

pub async fn handle_storage_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, id)): Path<(String, String)>,
    Query(_params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/storages/{}", cluster_prefix_owned, id);
    let title = format!("Storage Node {id}");

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "storages",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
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
                    let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
                    let chunk_engine_usage = entry
                        .map(|e| &e.chunk_engine_usage)
                        .cloned()
                        .unwrap_or_default();
                    let qos_config = entry.and_then(|e| e.storage_qos_config.clone());
                    let ctx = make_ctx(
                        &title,
                        "storages",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );

                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::storages::detail_page(
                            &ctx,
                            info,
                            health,
                            &space_info,
                            &chunk_engine_usage,
                            qos_config.as_ref(),
                            &id,
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "storages",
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
info_handler!(
    handle_ec_mappings,
    "EC Mappings",
    "ec_mappings",
    "ec-mappings",
    |ctx, info, params| views::ec_mappings::list_page(ctx, info, params)
);
// Clients page — needs client_sessions from cache (separate from RoutingInfo).
pub async fn handle_clients(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/clients", cluster_prefix_owned);

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                "Clients",
                "clients",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
                components::prefixed(bp, "/settings"),
            );
            Html(components::layout(&ctx, &content))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);
            let sessions = entry.and_then(|e| e.client_sessions.as_ref()).cloned();
            drop(cache);

            let ctx = make_ctx(
                "Clients",
                "clients",
                Some(&cluster.name),
                &rctx.cluster_list,
                routing_status,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(views::clients::list_page(&ctx, sessions.as_ref(), &params))
        }
    }
}
pub async fn handle_configs(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    // Fetch config versions from mgmtd so we can show node types that have
    // configs even if no nodes of that type are currently online (e.g. FUSE).
    let (config_versions, client_sessions) =
        match state.app.get_cluster_by_name(&cluster_name).await {
            Some(cluster) => {
                let client =
                    hf3fs_client::MgmtdClient::new(cluster.endpoints.clone(), cluster.name.clone())
                        .with_auth(cluster.auth_token.clone());
                let versions = client
                    .get_config_versions()
                    .await
                    .map(|r| r.versions)
                    .unwrap_or_default();
                let sessions = {
                    let cache = state.app.caches.read().await;
                    cache
                        .get(&cluster.name)
                        .and_then(|e| e.client_sessions.as_ref())
                        .cloned()
                };
                (versions, sessions)
            }
            None => (HashMap::new(), None),
        };

    with_cluster_info(
        &state,
        &cookies,
        &cluster_name,
        &params,
        "Configs",
        "configs",
        "configs",
        |ctx, info| {
            views::configs::list_page(
                ctx,
                info,
                &params,
                &config_versions,
                client_sessions.as_ref(),
            )
        },
    )
    .await
}

pub async fn handle_config_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, node_type_str, version_str)): Path<(String, String, String)>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!(
        "{}/configs/{}/{}",
        cluster_prefix_owned, node_type_str, version_str
    );
    let title = format!("Config: {}/{}", node_type_str, version_str);
    let routing_status = routing_status_for(&state.app, &cluster_name).await;

    let node_type = match components::parse_node_type(&node_type_str) {
        Some(nt) => nt,
        None => {
            let ctx = make_ctx(
                &title,
                "configs",
                Some(&cluster_name),
                &rctx.cluster_list,
                routing_status.clone(),
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            return Html(components::error_page(
                &ctx,
                &format!("Unknown node type: {}", node_type_str),
            ));
        }
    };

    // Parse version: "latest" → 0, number → exact version.
    let version: u64 = if version_str == "latest" {
        0
    } else {
        match version_str.parse() {
            Ok(v) => v,
            Err(_) => {
                let ctx = make_ctx(
                    &title,
                    "configs",
                    Some(&cluster_name),
                    &rctx.cluster_list,
                    routing_status.clone(),
                    &current_path,
                    &rctx,
                    bp,
                    &cluster_prefix_owned,
                );
                return Html(components::error_page(
                    &ctx,
                    &format!("Invalid config version: {}", version_str),
                ));
            }
        }
    };

    // Parse optional diff version from ?diff=...
    let diff_version_str = params.get("diff").cloned();
    let diff_version: Option<u64> = diff_version_str.as_deref().and_then(|d| {
        if d == "none" || d.is_empty() {
            None
        } else if d == "latest" {
            Some(0)
        } else {
            d.parse().ok()
        }
    });

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "configs",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(components::not_found_page(&ctx, "Cluster", &cluster_name))
        }
        Some(cluster) => {
            let client =
                hf3fs_client::MgmtdClient::new(cluster.endpoints.clone(), cluster.name.clone())
                    .with_auth(cluster.auth_token.clone());

            // Fetch primary config.
            let (config_content, config_desc, actual_version, error) =
                match client.get_config(node_type, version).await {
                    Ok(rsp) => match rsp.info {
                        Some(info) => (info.content, info.desc, info.config_version, None),
                        None => (
                            String::new(),
                            String::new(),
                            version,
                            Some("No config found for this node type and version.".to_string()),
                        ),
                    },
                    Err(e) => (String::new(), String::new(), version, Some(e.to_string())),
                };

            // Fetch diff config if requested.
            let (diff_content, diff_desc, _) = if let Some(dv) = diff_version {
                match client.get_config(node_type, dv).await {
                    Ok(rsp) => match rsp.info {
                        Some(info) => (
                            Some(info.content),
                            Some(info.desc),
                            Some(info.config_version),
                        ),
                        None => (None, None, None),
                    },
                    Err(_) => (None, None, None),
                }
            } else {
                (None, None, None)
            };

            // Fetch latest version number for the dropdown.
            let latest_version = match client.get_config_versions().await {
                Ok(rsp) => {
                    let type_key = components::node_type_str(&node_type);
                    rsp.versions.get(type_key).copied().unwrap_or(0)
                }
                Err(_) => actual_version,
            };

            let ctx = make_ctx(
                &title,
                "configs",
                Some(&cluster_name),
                &rctx.cluster_list,
                routing_status,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );

            let detail_params = views::configs::ConfigDetailParams {
                node_type_str: node_type_str.clone(),
                version_str: version_str.clone(),
                config_content,
                config_desc,
                diff_version_str: diff_version_str.filter(|d| d != "none" && !d.is_empty()),
                diff_content,
                diff_desc,
                latest_version,
                error,
            };
            Html(views::configs::detail_page(&ctx, &detail_params))
        }
    }
}

pub async fn handle_gc(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/gc", cluster_prefix_owned);

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                "GC Status",
                "gc",
                Some(&cluster_name),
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
                components::html_escape(&cluster_name),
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
                    let gc_disk_status = entry
                        .map(|e| &e.gc_disk_status)
                        .cloned()
                        .unwrap_or_default();
                    let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
                    let ctx = make_ctx(
                        "GC Status",
                        "gc",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );

                    Html(views::gc::list_page(
                        &ctx,
                        info,
                        &params,
                        &gc_disk_status,
                        &space_info,
                    ))
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "gc",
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

pub async fn handle_gc_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, id)): Path<(String, String)>,
    Query(_params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/gc/{}", cluster_prefix_owned, id);

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                "GC Worker",
                "gc",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(components::not_found_page(&ctx, "Cluster", &cluster_name))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let gc_disk_status = entry
                        .map(|e| &e.gc_disk_status)
                        .cloned()
                        .unwrap_or_default();
                    let gc_chain_index = entry
                        .map(|e| &e.gc_chain_index)
                        .cloned()
                        .unwrap_or_default();
                    let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
                    let title = format!("GC Worker {id}");
                    let ctx = make_ctx(
                        &title,
                        "gc",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );

                    Html(views::gc::detail_page(
                        &ctx,
                        info,
                        &id,
                        &gc_disk_status,
                        &gc_chain_index,
                        &space_info,
                    ))
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "gc",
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

// ---------------------------------------------------------------------------
// Handler: Query Chunk
// ---------------------------------------------------------------------------

pub async fn handle_chunks(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Response {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/chunks", cluster_prefix_owned);

    let mut chunk_id_input = params.get("chunk_id").cloned().unwrap_or_default();
    let chain_id_input = params.get("chain_id").cloned().unwrap_or_default();
    let path_input = params.get("path").cloned().unwrap_or_default();
    let offset_input = params.get("offset").cloned().unwrap_or_default();

    // A full mount path names the cluster it belongs to. When it is not this
    // page's cluster, jump to the right cluster instead of resolving the path
    // against the wrong meta service. This redirect runs before cluster
    // validation so it still works from an unknown-cluster URL.
    if !path_input.is_empty() && chunk_id_input.is_empty() {
        let clusters = state.app.list_clusters().await;
        if let crate::mount_path::PathCluster::Other(target) =
            crate::mount_path::classify(&path_input, &cluster_name, &clusters)
        {
            return redirect_to_cluster_page(&state, &target, "chunks", &params).into_response();
        }
    }

    // Validate the cluster before rendering any form or issuing RPCs.
    let cluster = match state.app.get_cluster_by_name(&cluster_name).await {
        Some(cluster) => cluster,
        None => {
            let ctx = make_ctx(
                "Query Chunk",
                "chunks",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            return cluster_not_found_page(&ctx, &cluster_name, bp).into_response();
        }
    };
    let routing_status = routing_status_for(&state.app, &cluster.name).await;
    let ctx = make_ctx(
        "Query Chunk",
        "chunks",
        Some(&cluster_name),
        &rctx.cluster_list,
        routing_status,
        &current_path,
        &rctx,
        bp,
        &cluster_prefix_owned,
    );

    // Path + offset query: resolve chunk ID from file path and offset before showing the form.
    let (resolved_path, _): (Option<String>, Option<u64>) = if !path_input.is_empty()
        && chunk_id_input.is_empty()
    {
        let offset: u64 = if offset_input.is_empty() {
            0
        } else {
            match views::chunks::parse_size(&offset_input) {
                Ok(v) => v,
                Err(e) => {
                    let err_content = format!(
                        r#"<div class="header"><h1>Query Chunk</h1></div>
<div style="color:#ef4444;padding:12px">Invalid offset: {e}</div>
<form method="GET" action="{cluster_prefix_owned}/chunks" style="padding:12px"><button type="submit" class="btn">Back</button></form>"#,
                    );
                    return Html(components::layout(&ctx, &err_content)).into_response();
                }
            }
        };

        // Get routing info for meta endpoint discovery.
        let (routing_info, cache_auth, meta_token) = {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let info = entry.and_then(|e| e.info.clone());
            (
                info,
                cluster.node_auth_token().to_string(),
                cluster.meta_token.clone(),
            )
        };

        let info = match routing_info {
            Some(i) => i,
            None => {
                return Html(components::error_page(
                    &ctx,
                    "Routing info not yet available. Please wait for refresh.",
                ))
                .into_response();
            }
        };

        let meta_endpoint = info.nodes.values().find_map(|n| {
            if n.node_type != hf3fs_client::NodeType::Meta {
                return None;
            }
            n.app
                .service_groups
                .iter()
                .find(|sg| sg.services.iter().any(|s| s == "MetaSerde"))
                .and_then(|sg| sg.endpoints.first())
                .map(|ep| crate::state::normalize_endpoint_pub(ep))
        });

        let meta_endpoint = match meta_endpoint {
            Some(ep) => ep,
            None => {
                let err_content = format!(
                    r#"<div class="header"><h1>Query Chunk</h1></div>
<div style="color:#ef4444;padding:12px">No meta node found in routing info.</div>
<form method="GET" action="{}/chunks" style="padding:12px"><button type="submit" class="btn">Back</button></form>"#,
                    cluster_prefix_owned
                );
                return Html(components::layout(&ctx, &err_content)).into_response();
            }
        };

        let meta_client =
            hf3fs_client::NodeClient::with_shared_http(state.app.http.clone(), meta_endpoint)
                .with_auth(cache_auth.clone());

        let clusters = state.app.list_clusters().await;
        let stat_path = crate::topology::rewrite_mount_path(&path_input, &clusters);

        match meta_client.stat_by_path(&stat_path, &meta_token).await {
            Ok(rsp) => {
                let inode_id = rsp
                    .get("stat")
                    .and_then(|v| v.get("id"))
                    .and_then(|v| v.as_str())
                    .and_then(|s| u64::from_str_radix(s.strip_prefix("0x").unwrap_or(s), 16).ok());
                let file_val = rsp
                    .get("stat")
                    .and_then(|v| v.get("type"))
                    .and_then(|t| t.get("value"))
                    .or_else(|| rsp.get("stat"));
                let layout = file_val.and_then(|v| v.get("layout"));
                let chunk_size = layout
                    .and_then(|v| v.get("chunkSize"))
                    .and_then(|v| v.as_u64());
                let version = layout
                    .and_then(|v| v.get("version"))
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0) as u16;

                match (inode_id, chunk_size) {
                    (Some(id), Some(cs)) if cs > 0 => {
                        let chunk_index = (offset / cs) as u32;
                        let cid = views::chunks::build_chunk_id_str(id, version, chunk_index);
                        chunk_id_input = cid;
                        (Some(path_input.clone()), Some(offset))
                    }
                    _ => {
                        let err_content = format!(
                            r#"<div class="header"><h1>Query Chunk</h1></div>
<div style="color:#ef4444;padding:12px">Cannot resolve file: invalid layout (chunkSize may be 0 or path is not a regular file).</div>
<form method="GET" action="{}/chunks" style="padding:12px"><button type="submit" class="btn">Back</button></form>"#,
                            cluster_prefix_owned
                        );
                        return Html(components::layout(&ctx, &err_content)).into_response();
                    }
                }
            }
            Err(e) => {
                let err_content = format!(
                    r#"<div class="header"><h1>Query Chunk</h1></div>
<div style="color:#ef4444;padding:12px">Meta stat failed: {}</div>
<form method="GET" action="{}/chunks" style="padding:12px"><button type="submit" class="btn">Back</button></form>"#,
                    components::html_escape(&e.to_string()),
                    cluster_prefix_owned
                );
                return Html(components::layout(&ctx, &err_content)).into_response();
            }
        }
    } else {
        (None, None)
    };

    // If no chunk_id provided, show empty form.
    if chunk_id_input.is_empty() {
        return Html(views::chunks::query_form(
            &ctx,
            "",
            "",
            &path_input,
            &offset_input,
        ))
        .into_response();
    }

    // Parse chunk ID.
    let parsed = match views::chunks::parse_chunk_id(&chunk_id_input) {
        Some(p) => p,
        None => {
            let content = r#"<div class="header"><h1>Query Chunk</h1></div>
<div style="color:#ef4444;padding:12px">Invalid chunk ID format. Expected: XXXXXXXX-XXXXXXXX-... (dash-separated hex, last segment may be 2-8 hex chars)</div>"#.to_string();
            return Html(components::layout(&ctx, &content)).into_response();
        }
    };

    // Get routing info from cache.
    let (routing_info, space_info, cache_auth, meta_token) = {
        let cache = state.app.caches.read().await;
        let entry = cache.get(&cluster.name);
        let info = entry.and_then(|e| e.info.clone());
        let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
        (
            info,
            space_info,
            cluster.node_auth_token().to_string(),
            cluster.meta_token.clone(),
        )
    };

    let info = match routing_info {
        Some(i) => i,
        None => {
            return Html(components::error_page(
                &ctx,
                "Routing info not yet available. Please wait for refresh.",
            ))
            .into_response();
        }
    };

    // Resolve chain ID.
    let (chain_id, chain_err): (Option<u32>, Option<String>) = if let Ok(id) =
        chain_id_input.trim().parse::<u32>()
    {
        (Some(id), None)
    } else if !chain_id_input.is_empty() {
        (None, Some(format!("Invalid chain ID: {chain_id_input}")))
    } else if let (Some(inode_id), Some(chunk_num)) = (parsed.inode_id, parsed.chunk_num) {
        // Try to resolve from routing info using inode layout.
        // We need the inode's layout (tableId, tableVersion, stripeSize, chunkSize)
        // to compute which chain the chunk belongs to.
        // Without a meta client this requires querying the meta service directly.
        // Attempt: find a meta node endpoint and call batchStat.
        let meta_endpoint = info.nodes.values().find_map(|n| {
            if n.node_type != hf3fs_client::NodeType::Meta {
                return None;
            }
            n.app
                .service_groups
                .iter()
                .find(|sg| sg.services.iter().any(|s| s == "MetaSerde"))
                .and_then(|sg| sg.endpoints.first())
                .map(|ep| crate::state::normalize_endpoint_pub(ep))
        });

        if let Some(ep) = meta_endpoint {
            let meta_client =
                hf3fs_client::NodeClient::with_shared_http(state.app.http.clone(), ep)
                    .with_auth(cache_auth.clone());
            match meta_client.batch_stat(vec![inode_id], &meta_token).await {
                Ok(rsp) => {
                    if let Some(Some(inode_val)) = rsp.inodes.first() {
                        // Inode JSON is wrapped: { type: { type: "File", value: { layout, length, … } } }
                        let file_val = inode_val
                            .get("type")
                            .and_then(|t| t.get("value"))
                            .unwrap_or(inode_val);
                        match select_chunk_layout(file_val, parsed.track.unwrap_or(0)).and_then(
                            |layout| {
                                parse_chunk_layout(layout, u64::from(chunk_num))
                                    .map(|(decoded, stripe)| (layout, decoded, stripe))
                            },
                        ) {
                            Ok((layout, decoded, stripe)) => {
                                let table_id = decoded.table_id;
                                let table_version = decoded.table_version;
                                let stripe_size = decoded.stripe_size as usize;
                                // Resolve the chain using the ChainRange layout.
                                // The inode layout contains chains:{type:"ChainRange", value:{baseIndex, shuffle, seed}}.
                                // We must expand ChainRange → chain_index_list then look up the chain table.
                                let chains_json = layout.get("chains");
                                let resolved = info
                                    .chain_tables
                                    .get(&table_id.to_string())
                                    .and_then(|versions| {
                                        versions.get(&table_version.to_string()).or_else(|| {
                                            components::get_latest_chain_table(versions).and_then(
                                                |ct| {
                                                    versions.values().find(|v| {
                                                        v.chain_table_version
                                                            == ct.chain_table_version
                                                    })
                                                },
                                            )
                                        })
                                    })
                                    .and_then(|ct| {
                                        // Determine the chain_index at position `stripe`.
                                        let chain_index: usize =
                                            if let Some(chains_val) = chains_json {
                                                if chains_val.get("type").and_then(|t| t.as_str())
                                                    == Some("ChainRange")
                                                {
                                                    // ChainRange: expand with gcc10_shuffle then pick stripe.
                                                    let base = chains_val
                                                        .get("value")
                                                        .and_then(|v| v.get("baseIndex"))
                                                        .and_then(|v| v.as_u64())
                                                        .unwrap_or(0)
                                                        as usize;
                                                    // seed is serialised as signed int64; use as_i64()
                                                    // then bit-cast to u64 to handle negative values.
                                                    let seed = chains_val
                                                        .get("value")
                                                        .and_then(|v| v.get("seed"))
                                                        .and_then(|v| {
                                                            v.as_u64().or_else(|| {
                                                                v.as_i64().map(|n| n as u64)
                                                            })
                                                        })
                                                        .unwrap_or(0);
                                                    hf3fs_client::expand_chain_range(
                                                        base,
                                                        stripe_size,
                                                        seed,
                                                    )[stripe]
                                                } else if chains_val
                                                    .get("type")
                                                    .and_then(|t| t.as_str())
                                                    == Some("ChainList")
                                                {
                                                    // ChainList: direct index array.
                                                    chains_val
                                                        .get("value")
                                                        .and_then(|v| v.get("chainIndexes"))
                                                        .and_then(|v| v.as_array())
                                                        .and_then(|arr| {
                                                            arr.get(stripe).and_then(|v| v.as_u64())
                                                        })
                                                        .unwrap_or(0)
                                                        as usize
                                                } else {
                                                    0
                                                }
                                            } else {
                                                0
                                            };

                                        if chain_index == 0 {
                                            return None;
                                        }
                                        // chain_index is 1-based.
                                        // Use modulo as the C++ RoutingInfo::getChainId does:
                                        //   index = (index - 1) % table->chains.size()
                                        if ct.chains.is_empty() {
                                            return None;
                                        }
                                        let idx = (chain_index - 1) % ct.chains.len();
                                        ct.chains.get(idx).copied()
                                    });
                                (
                                    resolved,
                                    if resolved.is_none() {
                                        Some(format!("Could not resolve chain from table {table_id} stripe {stripe}"))
                                    } else {
                                        None
                                    },
                                )
                            }
                            Err(error) => (None, Some(format!("Invalid file layout: {error}"))),
                        }
                    } else {
                        (None, Some(format!("Inode {} not found in meta", inode_id)))
                    }
                }
                Err(e) => (None, Some(format!("Meta batchStat failed: {e}"))),
            }
        } else {
            (None, Some("No meta node found in routing info".to_string()))
        }
    } else {
        // Variable-length chunk ID: cannot auto-resolve chain from inode layout.
        (None, Some("Cannot auto-resolve chain ID for variable-length chunk IDs; please specify a chain ID".to_string()))
    };

    let chain_id = match chain_id {
        Some(id) => id,
        None => {
            // Can't proceed without chain_id.
            let result = views::chunks::ChunkQueryResult {
                parsed,
                chain_id: 0,
                chain_resolution_error: chain_err,
                inode_json: None,
                replicas: vec![],
                input_path: resolved_path.clone(),
            };
            return Html(views::chunks::result_page(
                &ctx,
                &space_info,
                &chunk_id_input,
                &chain_id_input,
                &path_input,
                &offset_input,
                &result,
            ))
            .into_response();
        }
    };

    // Fetch inode info for display (even if chain_id was provided manually).
    // Only possible for standard 16-byte chunk IDs with a valid inode_id.
    let inode_json: Option<serde_json::Value> =
        if let Some(inode_id) = parsed.inode_id.filter(|&id| id != 0 && id != u64::MAX) {
            let meta_endpoint = info.nodes.values().find_map(|n| {
                if n.node_type != hf3fs_client::NodeType::Meta {
                    return None;
                }
                n.app
                    .service_groups
                    .iter()
                    .find(|sg| sg.services.iter().any(|s| s == "MetaSerde"))
                    .and_then(|sg| sg.endpoints.first())
                    .map(|ep| crate::state::normalize_endpoint_pub(ep))
            });
            if let Some(ep) = meta_endpoint {
                let meta_client =
                    hf3fs_client::NodeClient::with_shared_http(state.app.http.clone(), ep)
                        .with_auth(cache_auth.clone());
                meta_client
                    .batch_stat(vec![inode_id], &meta_token)
                    .await
                    .ok()
                    .and_then(|rsp| rsp.inodes.into_iter().next())
                    .flatten()
            } else {
                None
            }
        } else {
            None
        };

    // Find all targets for this chain from routing info.
    let chain_targets: Vec<(u64, u32)> = info // (target_id, node_id)
        .chains
        .get(&chain_id.to_string())
        .map(|chain| {
            chain
                .targets
                .iter()
                .filter_map(|ct| {
                    info.targets
                        .get(&ct.target_id.to_string())
                        .map(|t| (ct.target_id, t.node_id.unwrap_or(0)))
                })
                .collect()
        })
        .unwrap_or_default();

    // Build per-target storage endpoints.
    struct TargetMeta {
        target_id: u64,
        node_id: u32,
        hostname: String,
        endpoint: String,
        is_head: bool,
        is_tail: bool,
        disk_index: u32,
        local_state: hf3fs_client::LocalTargetState,
        public_state: hf3fs_client::PublicTargetState,
    }

    let target_metas: Vec<TargetMeta> = chain_targets
        .iter()
        .enumerate()
        .filter_map(|(idx, (tid, nid))| {
            let node_info = info.nodes.get(&nid.to_string())?;
            let endpoint = node_info
                .app
                .service_groups
                .iter()
                .find(|sg| sg.services.iter().any(|s| s == "StorageSerde"))
                .and_then(|sg| sg.endpoints.first())
                .map(|ep| crate::state::normalize_endpoint_pub(ep))?;
            let target_info = info.targets.get(&tid.to_string())?;
            let chain = info.chains.get(&chain_id.to_string())?;
            let n = chain.targets.len();
            let is_head = idx == 0;
            let is_tail = idx + 1 == n;
            Some(TargetMeta {
                target_id: *tid,
                node_id: *nid,
                hostname: node_info.app.hostname.clone(),
                endpoint,
                is_head,
                is_tail,
                disk_index: target_info.disk_index.unwrap_or(0),
                local_state: target_info.local_state,
                public_state: target_info.public_state,
            })
        })
        .collect();

    // Concurrently query each target.
    let chunk_id_str = parsed.raw_hex.clone();
    let shared_http = state.app.http.clone();
    let futs: Vec<_> = target_metas
        .iter()
        .map(|tm| {
            let ep = tm.endpoint.clone();
            let auth = cache_auth.clone();
            let cid = chunk_id_str.clone();
            let http = shared_http.clone();
            async move {
                let client = hf3fs_client::NodeClient::with_shared_http(http, ep).with_auth(auth);
                client.query_chunk(chain_id, &cid).await
            }
        })
        .collect();
    let rsp_list = futures::future::join_all(futs).await;

    let replicas: Vec<views::chunks::ChunkReplicaResult> = target_metas
        .into_iter()
        .zip(rsp_list)
        .map(|(tm, rsp)| {
            let rsp = rsp.map_err(|e| e.to_string());
            let target_json = rsp.as_ref().ok().map(|r| r.target.clone());
            views::chunks::ChunkReplicaResult {
                node_id: tm.node_id,
                node_hostname: tm.hostname,
                target_id: tm.target_id,
                is_head: tm.is_head,
                is_tail: tm.is_tail,
                disk_index: tm.disk_index,
                local_state: components::local_state_str(&tm.local_state).to_string(),
                public_state: components::public_state_str(&tm.public_state).to_string(),
                target_json,
                endpoint: tm.endpoint.clone(),
                auth_token: cache_auth.clone(),
                rsp,
            }
        })
        .collect();

    let result = views::chunks::ChunkQueryResult {
        parsed,
        chain_id,
        chain_resolution_error: chain_err,
        inode_json,
        replicas,
        input_path: resolved_path.clone(),
    };

    Html(views::chunks::result_page(
        &ctx,
        &space_info,
        &chunk_id_input,
        &chain_id_input,
        &path_input,
        &offset_input,
        &result,
    ))
    .into_response()
}

// ---------------------------------------------------------------------------
// Handler: Check Chunk — API endpoint used by the JS "Check" button
// ---------------------------------------------------------------------------

#[derive(serde::Deserialize)]
pub struct CheckChunkParams {
    endpoint: String,
    auth_token: String,
    chain_id: u32,
    chain_ver: u32,
    chunk_id: String,
    length: u32,
}

pub async fn handle_chunk_check(Query(params): Query<CheckChunkParams>) -> Response {
    let parsed_endpoint = match reqwest::Url::parse(&params.endpoint) {
        Ok(u) if matches!(u.scheme(), "http" | "https") && u.host_str().is_some() => u,
        _ => {
            return axum::response::Response::builder()
                .status(axum::http::StatusCode::BAD_REQUEST)
                .header("Content-Type", "application/json")
                .body(axum::body::Body::from(
                    serde_json::json!({"ok": false, "error": "invalid endpoint URL"}).to_string(),
                ))
                .unwrap();
        }
    };
    static HTTP_CLIENT: std::sync::OnceLock<Result<reqwest::Client, String>> =
        std::sync::OnceLock::new();
    let http_client = match HTTP_CLIENT.get_or_init(|| {
        reqwest::Client::builder()
            .no_proxy()
            .timeout(std::time::Duration::from_secs(30))
            .build()
            .map_err(|e| e.to_string())
    }) {
        Ok(c) => c.clone(),
        Err(err) => {
            return axum::response::Response::builder()
                .status(axum::http::StatusCode::INTERNAL_SERVER_ERROR)
                .header("Content-Type", "application/json")
                .body(axum::body::Body::from(
                    serde_json::json!({"ok": false, "error": err}).to_string(),
                ))
                .unwrap();
        }
    };
    let client = hf3fs_client::NodeClient::with_shared_http(http_client, parsed_endpoint.to_string())
        .with_auth(params.auth_token.clone());
    let result = client
        .check_chunk(
            params.chain_id,
            params.chain_ver,
            &params.chunk_id,
            params.length,
        )
        .await;
    let body = match result {
        Ok((len, csum_type, csum_val)) => serde_json::json!({
            "ok": true,
            "length": len,
            "checksumType": csum_type,
            "checksumValue": format!("0x{:08X}", { !csum_val }),
        }),
        Err(e) => serde_json::json!({
            "ok": false,
            "error": e.to_string(),
        }),
    };
    axum::response::Response::builder()
        .header("Content-Type", "application/json")
        .body(axum::body::Body::from(body.to_string()))
        .unwrap()
}

pub async fn handle_gc_disk_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, gc_id, storage_node_id, disk_index)): Path<(
        String,
        String,
        String,
        String,
    )>,
    Query(_params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!(
        "{}/gc/{}/disk/{}/{}",
        cluster_prefix_owned, gc_id, storage_node_id, disk_index
    );
    let gc_node_id: u32 = gc_id.parse().unwrap_or(0);
    let storage_nid: u32 = storage_node_id.parse().unwrap_or(0);
    let disk_idx: u32 = disk_index.parse().unwrap_or(0);
    let title = format!("Storage Node {storage_node_id} Disk {disk_index}");

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "gc",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(components::not_found_page(&ctx, "Cluster", &cluster_name))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);
            let gc_disk_status = entry
                .map(|e| &e.gc_disk_status)
                .cloned()
                .unwrap_or_default();
            let gc_chain_index = entry
                .map(|e| &e.gc_chain_index)
                .cloned()
                .unwrap_or_default();
            let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
            drop(cache);

            let ctx = make_ctx(
                &title,
                "gc",
                Some(&cluster.name),
                &rctx.cluster_list,
                routing_status,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(views::gc::disk_detail_page(
                &ctx,
                gc_node_id,
                storage_nid,
                disk_idx,
                &gc_disk_status,
                &gc_chain_index,
                &space_info,
            ))
        }
    }
}

pub async fn handle_gc_chain_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, chain_id)): Path<(String, String)>,
    Query(_params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/gc-chain/{}", cluster_prefix_owned, chain_id);
    let chain_id_u32: u32 = chain_id.parse().unwrap_or(0);
    let title = format!("GC Chain {chain_id}");

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "gc",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(components::not_found_page(&ctx, "Cluster", &cluster_name))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);
            let gc_disk_status = entry
                .map(|e| &e.gc_disk_status)
                .cloned()
                .unwrap_or_default();
            let gc_chain_index = entry
                .map(|e| &e.gc_chain_index)
                .cloned()
                .unwrap_or_default();
            let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
            drop(cache);

            let ctx = make_ctx(
                &title,
                "gc",
                Some(&cluster.name),
                &rctx.cluster_list,
                routing_status,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(views::gc::chain_detail_page(
                &ctx,
                chain_id_u32,
                &gc_disk_status,
                &gc_chain_index,
                &space_info,
            ))
        }
    }
}

// ---------------------------------------------------------------------------
// Cluster-scoped detail page handlers
// ---------------------------------------------------------------------------

pub async fn handle_node_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, id)): Path<(String, String)>,
    Query(_params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/nodes/{}", cluster_prefix_owned, id);
    let title = format!("Node {id}");

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "nodes",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(components::not_found_page(&ctx, "Cluster", &cluster_name))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();
                    let chunk_engine_usage = entry
                        .map(|e| &e.chunk_engine_usage)
                        .cloned()
                        .unwrap_or_default();
                    let gc_disk_status = entry
                        .map(|e| &e.gc_disk_status)
                        .cloned()
                        .unwrap_or_default();
                    let gc_chain_index = entry
                        .map(|e| &e.gc_chain_index)
                        .cloned()
                        .unwrap_or_default();
                    let qos_config = entry.and_then(|e| e.storage_qos_config.clone());
                    let ctx = make_ctx(
                        &title,
                        "nodes",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );

                    match entry.and_then(|e| e.chain_health()) {
                        Some(health) => Html(views::nodes::detail_page(
                            &ctx,
                            info,
                            health,
                            &id,
                            &space_info,
                            &chunk_engine_usage,
                            &gc_disk_status,
                            &gc_chain_index,
                            qos_config.as_ref(),
                        )),
                        None => Html(components::error_page(
                            &ctx,
                            "Routing info not yet available.",
                        )),
                    }
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "nodes",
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
detail_handler!(
    handle_ec_mapping_detail,
    "EC Mapping",
    "ec_mappings",
    "ec-mappings",
    |ctx, info, id| views::ec_mappings::detail_page(ctx, info, id)
);

// EC Mapping bucket space view — needs routing info + space_info cache.
pub async fn handle_ec_mapping_space(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, id)): Path<(String, String)>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let bp = &state.base_path;
    let cluster_prefix_owned = format!("{}/{}", bp, cluster_name);
    let current_path = format!("{}/ec-mappings/{}/space", cluster_prefix_owned, id);
    let mapping_id: u32 = id.parse().unwrap_or(0);

    // Default bucket_size: try cr_group_size from the mapping, fallback to 8
    let bucket_size: usize = params
        .get("bucket_size")
        .and_then(|s| s.parse().ok())
        .unwrap_or(0);

    let mode = params.get("mode").map(|s| s.as_str()).unwrap_or("both");

    let exclude_non_serving = params
        .get("exclude_non_serving")
        .map(|s| s == "1" || s == "true")
        .unwrap_or(true); // default on, hidden field sends 0 when unchecked

    let expected_capacity = params.get("expected_capacity").and_then(|s| {
        let s = s.trim();
        if s.is_empty() {
            return None;
        }
        components::parse_capacity(s)
    });

    let capacity_margin: f64 = params
        .get("capacity_margin")
        .and_then(|s| s.parse().ok())
        .map(|v: f64| v / 100.0) // user inputs percentage, convert to fraction
        .unwrap_or(0.05); // default 5%

    let focus_bucket: Option<usize> = params.get("focus_bucket").and_then(|s| s.parse().ok());

    let view = params.get("view").map(|s| s.as_str()).unwrap_or("buckets");

    let title = format!("EC Mapping {id} - Bucket Space");

    match state.app.get_cluster_by_name(&cluster_name).await {
        None => {
            let ctx = make_ctx(
                &title,
                "ec_mappings",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                bp,
                &cluster_prefix_owned,
            );
            Html(components::not_found_page(&ctx, "Cluster", &cluster_name))
        }
        Some(cluster) => {
            let cache = state.app.caches.read().await;
            let entry = cache.get(&cluster.name);
            let routing_status = entry.map(build_routing_status);

            match entry.and_then(|e| e.info.as_ref()) {
                Some(info) => {
                    let space_info = entry.map(|e| &e.space_info).cloned().unwrap_or_default();

                    // Resolve bucket_size from mapping if not specified
                    let bs = if bucket_size > 0 {
                        bucket_size
                    } else {
                        info.cr_ec_mappings
                            .get(&id)
                            .map(|m| m.cr_group_size as usize)
                            .unwrap_or(8)
                    };

                    let ctx = make_ctx(
                        &title,
                        "ec_mappings",
                        Some(&cluster.name),
                        &rctx.cluster_list,
                        routing_status,
                        &current_path,
                        &rctx,
                        bp,
                        &cluster_prefix_owned,
                    );
                    Html(views::ec_space::page(views::ec_space::PageParams {
                        ctx: &ctx,
                        info,
                        space_info: &space_info,
                        mapping_id,
                        bucket_size: bs,
                        mode,
                        exclude_non_serving,
                        expected_capacity,
                        capacity_margin,
                        focus_bucket,
                        view,
                    }))
                }
                None => {
                    let err_msg = entry
                        .and_then(|e| e.last_error.as_deref())
                        .unwrap_or("Routing info not yet available.");
                    let ctx = make_ctx(
                        "Error",
                        "ec_mappings",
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

// ---------------------------------------------------------------------------
// Handlers: SSO (Logto / OpenID Connect)
// ---------------------------------------------------------------------------

/// Cookie path for the SSO cookies: scoped to this deployment's base path so
/// they are not sent to other applications on the same host.
fn sso_cookie_path(state: &WrappedState) -> String {
    if state.base_path.is_empty() {
        "/".to_string()
    } else {
        state.base_path.clone()
    }
}

/// Restrict the post-login redirect to this deployment. Absolute URLs and
/// protocol-relative paths are rejected to avoid an open redirect.
fn sanitize_return_to(state: &WrappedState, next: Option<&str>) -> String {
    let default = if state.base_path.is_empty() {
        "/".to_string()
    } else {
        state.base_path.clone()
    };
    let Some(next) = next else {
        return default;
    };
    let next = next.trim();
    if !next.starts_with('/')
        || next.starts_with("//")
        || next.chars().any(|character| character.is_control())
    {
        return default;
    }
    if state.base_path.is_empty() {
        return next.to_string();
    }
    if next == state.base_path || next.starts_with(&format!("{}/", state.base_path)) {
        next.to_string()
    } else {
        default
    }
}

async fn render_sso_error(
    state: &WrappedState,
    title: &str,
    message: &str,
    status: axum::http::StatusCode,
) -> Response {
    // These pages are reachable without authentication, so they must not
    // disclose application data. Render them with an empty navigation context
    // instead of the normal (cluster-aware) layout context.
    let rctx = crate::context::RequestContext {
        cluster_list: Vec::new(),
        default_cluster_prefix: String::new(),
        sso_enabled: state.app.sso.enabled(),
        sso_user: None,
    };
    let ctx = make_mgmt_ctx(
        title,
        "login",
        &[],
        "/sso/callback",
        &rctx,
        &state.base_path,
        "",
    );
    let content = format!(
        r#"<div class="header">
  <h1>{title}</h1>
</div>
<div class="error-box">{message}</div>
<p style="margin-top:16px"><a href="{home}">Back to the dashboard</a></p>"#,
        title = components::html_escape(title),
        message = components::html_escape(message),
        home = components::prefixed(&state.base_path, "/"),
    );
    (status, Html(components::layout(&ctx, &content))).into_response()
}

/// Start the SSO login: stores the login state in a short-lived cookie and
/// redirects the browser to the identity provider.
pub async fn handle_sso_login(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Query(params): Query<HashMap<String, String>>,
) -> Response {
    if !state.app.sso.enabled() {
        return redirect_to(&state, "/").into_response();
    }
    let return_to = sanitize_return_to(&state, params.get("next").map(String::as_str));
    match state.app.sso.begin_login(&return_to).await {
        Ok((url, pending)) => {
            let cookie = Cookie::build((sso::PENDING_COOKIE, pending.encode()))
                .path(sso_cookie_path(&state))
                .http_only(true)
                .same_site(SameSite::Lax)
                .secure(state.app.sso.secure_cookie())
                .max_age(tower_cookies::cookie::time::Duration::seconds(
                    sso::PENDING_COOKIE_TTL_SECS as i64,
                ))
                .build();
            cookies.add(cookie);
            Redirect::to(&url).into_response()
        }
        Err(err) => {
            eprintln!("[ERROR] SSO login could not start: {err}");
            render_sso_error(
                &state,
                "Sign-in unavailable",
                &err.public,
                axum::http::StatusCode::BAD_GATEWAY,
            )
            .await
        }
    }
}

/// OIDC redirect URI. Validates the login state, exchanges the authorization
/// code, enforces the allow-list / role requirements and creates the session.
pub async fn handle_sso_callback(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Query(params): Query<HashMap<String, String>>,
) -> Response {
    if !state.app.sso.enabled() {
        return redirect_to(&state, "/").into_response();
    }

    let pending = cookies
        .get(sso::PENDING_COOKIE)
        .and_then(|cookie| PendingLogin::decode(cookie.value()));
    // The pending-login state is single-use.
    cookies.remove(
        Cookie::build((sso::PENDING_COOKIE, String::new()))
            .path(sso_cookie_path(&state))
            .build(),
    );

    if let Some(error) = params.get("error") {
        let description = params
            .get("error_description")
            .map(String::as_str)
            .unwrap_or("");
        let message = if description.is_empty() {
            format!("The identity provider rejected the sign-in request: {error}.")
        } else {
            format!("The identity provider rejected the sign-in request: {error} ({description}).")
        };
        return render_sso_error(
            &state,
            "Sign-in rejected",
            &message,
            axum::http::StatusCode::FORBIDDEN,
        )
        .await;
    }

    let (Some(code), Some(returned_state), Some(pending)) =
        (params.get("code"), params.get("state"), pending)
    else {
        return render_sso_error(
            &state,
            "Sign-in session expired",
            "The sign-in attempt expired or the browser did not return the login state. Please sign in again.",
            axum::http::StatusCode::BAD_REQUEST,
        )
        .await;
    };
    if pending.state() != returned_state {
        return render_sso_error(
            &state,
            "Sign-in failed",
            "The login state did not match. Please sign in again.",
            axum::http::StatusCode::BAD_REQUEST,
        )
        .await;
    }

    match state.app.sso.complete_login(code, &pending).await {
        Ok(session) => {
            let redirect_target = sanitize_return_to(&state, Some(pending.return_to()));
            let sid = state.app.sso.create_session(session);
            let cookie = Cookie::build((sso::SESSION_COOKIE, sid))
                .path(sso_cookie_path(&state))
                .http_only(true)
                .same_site(SameSite::Lax)
                .secure(state.app.sso.secure_cookie())
                .max_age(tower_cookies::cookie::time::Duration::seconds(
                    state.app.sso.session_ttl_secs() as i64,
                ))
                .build();
            cookies.add(cookie);
            Redirect::to(&redirect_target).into_response()
        }
        Err(err) => {
            eprintln!("[WARN] SSO login failed: {err}");
            let status = if err.denied {
                axum::http::StatusCode::FORBIDDEN
            } else {
                axum::http::StatusCode::BAD_GATEWAY
            };
            render_sso_error(&state, "Sign-in failed", &err.public, status).await
        }
    }
}

/// Sign out: drop the local session, clear the password cookie and, when
/// configured, redirect through the identity provider's end-session endpoint.
pub async fn handle_sso_logout(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
) -> Response {
    if !state.app.sso.enabled() {
        return axum::http::StatusCode::NOT_FOUND.into_response();
    }
    let session = if state.app.sso.enabled() {
        sso::session_from_cookies(&cookies, &state.app)
    } else {
        None
    };
    if let Some(cookie) = cookies.get(sso::SESSION_COOKIE) {
        state.app.sso.remove_session(cookie.value());
    }
    cookies.remove(
        Cookie::build((sso::SESSION_COOKIE, String::new()))
            .path(sso_cookie_path(&state))
            .build(),
    );
    if let Some(session) = session {
        if let Some(url) = state.app.sso.logout_url(&session).await {
            return Redirect::to(&url).into_response();
        }
    }
    redirect_to(&state, "/").into_response()
}

// ---------------------------------------------------------------------------
// Handlers: Settings (clusters + refresh settings)
// ---------------------------------------------------------------------------

pub async fn handle_settings(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let clusters = state.app.list_clusters().await;

    let cache = state.app.caches.read().await;
    let mut cluster_statuses = std::collections::HashMap::new();
    for c in &clusters {
        let status = match cache.get(&c.name) {
            Some(entry) => build_routing_status(entry),
            None => components::RoutingInfoStatus::default(),
        };
        cluster_statuses.insert(c.name.clone(), status);
    }
    drop(cache);

    let message = params.get("msg").map(|m| match m.as_str() {
        "ok" => "Settings updated successfully.",
        "error" => "Error: Failed to update settings.",
        _ => m.as_str(),
    });

    let current_interval = state.app.get_refresh_interval_secs().await;
    let ctx = make_mgmt_ctx(
        "Settings",
        "settings",
        &rctx.cluster_list,
        "/settings",
        &rctx,
        &state.base_path,
        &rctx.default_cluster_prefix,
    );
    Html(views::settings::page(
        &ctx,
        &clusters,
        &cluster_statuses,
        current_interval,
        message,
    ))
}

#[derive(serde::Deserialize)]
pub struct SettingsUpdateForm {
    refresh_interval: u64,
}

pub async fn handle_settings_update(
    State(state): State<Arc<WrappedState>>,
    Form(form): Form<SettingsUpdateForm>,
) -> impl IntoResponse {
    let interval = form.refresh_interval.clamp(1, 3600);
    match state.app.set_refresh_interval_secs(interval).await {
        Ok(_) => {
            state
                .refresh_interval_secs
                .store(interval, std::sync::atomic::Ordering::Relaxed);
            redirect_to(&state, "/settings?msg=ok").into_response()
        }
        Err(_) => redirect_to(&state, "/settings?msg=error").into_response(),
    }
}

pub async fn handle_cluster_add_form(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Query(_params): Query<HashMap<String, String>>,
) -> impl IntoResponse {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let ctx = make_mgmt_ctx(
        "Add Cluster",
        "settings",
        &rctx.cluster_list,
        "/settings/clusters/add",
        &rctx,
        &state.base_path,
        &rctx.default_cluster_prefix,
    );
    Html(views::settings::add_cluster_form(&ctx)).into_response()
}

#[derive(serde::Deserialize)]
pub struct ClusterForm {
    name: String,
    endpoint1: String,
    #[serde(default)]
    endpoint2: String,
    #[serde(default)]
    endpoint3: String,
    #[serde(default)]
    auth_token: String,
    #[serde(default)]
    secondary_auth_token: String,
    #[serde(default)]
    clear_secondary_auth_token: bool,
    #[serde(default)]
    meta_token: String,
}

pub async fn handle_cluster_add(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Form(form): Form<ClusterForm>,
) -> impl IntoResponse {
    match state
        .app
        .add_cluster(
            &form.name,
            &form.endpoint1,
            &form.endpoint2,
            &form.endpoint3,
            &form.auth_token,
            &form.secondary_auth_token,
            &form.meta_token,
        )
        .await
    {
        Ok(()) => {
            if let Some(cluster) = state.app.get_cluster_by_name(&form.name).await {
                state.app.refresh_cluster(&cluster).await;
            }
            redirect_to(&state, "/settings").into_response()
        }
        Err(e) => {
            let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
            let ctx = make_mgmt_ctx(
                "Error",
                "settings",
                &rctx.cluster_list,
                "/settings/clusters/add",
                &rctx,
                &state.base_path,
                &rctx.default_cluster_prefix,
            );
            Html(components::error_page(
                &ctx,
                &format!("Failed to add cluster: {e}"),
            ))
            .into_response()
        }
    }
}

pub async fn handle_cluster_edit_form(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(name): Path<String>,
    Query(_params): Query<HashMap<String, String>>,
) -> impl IntoResponse {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    match state.app.get_cluster_by_name(&name).await {
        Some(cluster) => {
            let current_path = format!("/settings/clusters/{name}/edit");
            let ctx = make_mgmt_ctx(
                "Edit Cluster",
                "settings",
                &rctx.cluster_list,
                &current_path,
                &rctx,
                &state.base_path,
                &rctx.default_cluster_prefix,
            );
            Html(views::settings::edit_cluster_form(&ctx, &cluster)).into_response()
        }
        None => {
            let ctx = make_mgmt_ctx(
                "Error",
                "settings",
                &rctx.cluster_list,
                "/settings",
                &rctx,
                &state.base_path,
                &rctx.default_cluster_prefix,
            );
            Html(components::error_page(
                &ctx,
                &format!("Cluster '{name}' not found"),
            ))
            .into_response()
        }
    }
}

pub async fn handle_cluster_edit(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(old_name): Path<String>,
    Form(form): Form<ClusterForm>,
) -> impl IntoResponse {
    let auth_token = if form.auth_token.is_empty() {
        state
            .app
            .get_cluster_by_name(&old_name)
            .await
            .map(|c| c.auth_token)
            .unwrap_or_default()
    } else {
        form.auth_token
    };
    let secondary_auth_token = if form.clear_secondary_auth_token {
        Some("")
    } else if form.secondary_auth_token.is_empty() {
        None
    } else {
        Some(form.secondary_auth_token.as_str())
    };
    match state
        .app
        .update_cluster(
            &old_name,
            &form.name,
            &form.endpoint1,
            &form.endpoint2,
            &form.endpoint3,
            &auth_token,
            secondary_auth_token,
            &form.meta_token,
        )
        .await
    {
        Ok(()) => {
            if let Some(cluster) = state.app.get_cluster_by_name(&form.name).await {
                state.app.refresh_cluster(&cluster).await;
            }
            redirect_to(&state, "/settings").into_response()
        }
        Err(e) => {
            let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
            let ctx = make_mgmt_ctx(
                "Error",
                "settings",
                &rctx.cluster_list,
                "/settings",
                &rctx,
                &state.base_path,
                &rctx.default_cluster_prefix,
            );
            Html(components::error_page(
                &ctx,
                &format!("Failed to update cluster: {e}"),
            ))
            .into_response()
        }
    }
}

pub async fn handle_cluster_delete(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(name): Path<String>,
) -> impl IntoResponse {
    match state.app.delete_cluster(&name).await {
        Ok(()) => redirect_to(&state, "/settings").into_response(),
        Err(e) => {
            let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
            let ctx = make_mgmt_ctx(
                "Error",
                "settings",
                &rctx.cluster_list,
                "/settings",
                &rctx,
                &state.base_path,
                &rctx.default_cluster_prefix,
            );
            Html(components::error_page(
                &ctx,
                &format!("Failed to delete cluster: {e}"),
            ))
            .into_response()
        }
    }
}

// ---------------------------------------------------------------------------
// Handler: Disk alerts and refresh
// ---------------------------------------------------------------------------

#[derive(serde::Deserialize)]
pub struct DiskAlertsParams {
    instance: Option<String>,
    after: Option<u64>,
}

pub async fn handle_disk_alerts(
    State(state): State<Arc<WrappedState>>,
    Query(params): Query<DiskAlertsParams>,
) -> impl IntoResponse {
    let response = state
        .app
        .get_disk_alerts(params.instance.as_deref(), params.after)
        .await;
    (
        [(axum::http::header::CACHE_CONTROL, "no-store")],
        axum::Json(response),
    )
}

#[derive(serde::Deserialize)]
pub struct RefreshForm {
    redirect: Option<String>,
}

pub async fn handle_refresh(
    State(state): State<Arc<WrappedState>>,
    Form(form): Form<RefreshForm>,
) -> Redirect {
    state.app.refresh_all_clusters().await;
    // `form.redirect` is already a full absolute path (including base_path prefix)
    // produced by `ctx.current_path` in layout.rs, so use it directly rather than
    // calling redirect_to() which would prepend base_path a second time.
    // Validate that it starts with '/' to prevent open-redirect to external URLs.
    let path = form.redirect.unwrap_or_default();
    let path = if path.starts_with('/') {
        path
    } else {
        components::prefixed(&state.base_path, "/")
    };
    Redirect::to(&path)
}

// ---------------------------------------------------------------------------
// Fallback: 404
// ---------------------------------------------------------------------------

pub async fn handle_404(
    State(state): State<Arc<WrappedState>>,
    uri: axum::http::Uri,
) -> impl IntoResponse {
    eprintln!("[WARN] 404 Not Found: {uri}");
    // API clients get JSON errors, never an HTML page.
    let path = if state.base_path.is_empty() {
        uri.path().to_string()
    } else {
        uri.path()
            .strip_prefix(&state.base_path)
            .map(str::to_string)
            .unwrap_or_else(|| uri.path().to_string())
    };
    if path.starts_with("/api/") {
        let body = serde_json::json!({
            "error": "not_found",
            "message": format!("no such API endpoint: {path}"),
        })
        .to_string();
        return (
            axum::http::StatusCode::NOT_FOUND,
            [
                (
                    axum::http::header::CONTENT_TYPE,
                    "application/json; charset=utf-8",
                ),
                (axum::http::header::CACHE_CONTROL, "no-store"),
            ],
            body,
        )
            .into_response();
    }
    let clusters = state.app.list_clusters().await;
    let cluster_list: Vec<components::ClusterNavItem> = clusters
        .iter()
        .map(|c| components::ClusterNavItem {
            name: c.name.clone(),
            is_test: c.is_test,
            media_kind: None,
        })
        .collect();
    let default_prefix = cluster_list
        .first()
        .map(|c| format!("{}/{}", state.base_path, c.name))
        .unwrap_or_default();
    let current_path = uri.path().to_string();
    let ctx = components::LayoutContext {
        title: "Page not found",
        active_page: "not_found",
        cluster_name: None,
        clusters: &cluster_list,
        sso_enabled: state.app.sso.enabled(),
        sso_user: None,
        routing_status: None,
        current_path: &current_path,
        show_cluster_selector: false,
        base_path: &state.base_path,
        cluster_prefix: "",
        default_cluster_prefix: &default_prefix,
        topbar_extra: None,
    };
    let escaped_path = components::html_escape(&uri.to_string());
    let dashboard_href = components::prefixed(&state.base_path, "/dashboard");
    let settings_href = components::prefixed(&state.base_path, "/settings");
    let content = format!(
        r#"<div class="notfound-card">
  <div class="notfound-code">404</div>
  <h1>Page not found</h1>
  <p class="notfound-path">Nothing lives at <code>{escaped_path}</code>.</p>
  <div class="form-actions" style="justify-content:center">
    <a class="btn" href="{dashboard_href}">Go to dashboard</a>
    <a class="btn-secondary" href="{settings_href}">Cluster settings</a>
  </div>
</div>"#,
    );
    (
        axum::http::StatusCode::NOT_FOUND,
        Html(components::layout(&ctx, &content)),
    )
        .into_response()
}

// A chunk's track identifies its immutable layout, including during migration.
pub(crate) fn select_chunk_layout(
    file: &serde_json::Value,
    track: u16,
) -> Result<&serde_json::Value, String> {
    ["layout", "secondaryLayout"]
        .into_iter()
        .filter_map(|key| file.get(key))
        .filter(|layout| layout.is_object())
        .find(|layout| {
            layout.get("version").and_then(|v| v.as_u64()).unwrap_or(0) == u64::from(track)
        })
        .ok_or_else(|| format!("no layout for chunk track {track}"))
}

// Decode Q/G with their wire types: malformed or out-of-range parameters must not
// silently fall back to the legacy modulo mapping.
pub(crate) fn parse_chunk_layout(
    value: &serde_json::Value,
    chunk: u64,
) -> Result<(hf3fs_client::InodeLayout, usize), String> {
    let layout: hf3fs_client::InodeLayout =
        serde_json::from_value(value.clone()).map_err(|e| e.to_string())?;
    if layout.table_id == 0 || layout.chunk_size == 0 {
        return Err("chunkSize/tableId is zero".into());
    }
    let slot = layout.chain_slot(chunk)?;
    Ok((layout, slot))
}

#[cfg(test)]
mod progressive_layout_tests {
    use super::{parse_chunk_layout, select_chunk_layout};
    use serde_json::json;

    #[test]
    fn migration_uses_the_chunks_own_layout() {
        let file = json!({
            "layout":{"version":2,"tableId":1,"chunkSize":524288,"stripeSize":200,"stripeQuotaChunks":8,"stripeGrowthFactor":4},
            "secondaryLayout":{"version":1,"tableId":1,"chunkSize":524288,"stripeSize":200}
        });
        assert_eq!(
            parse_chunk_layout(select_chunk_layout(&file, 2).unwrap(), 8)
                .unwrap()
                .1,
            1
        );
        assert_eq!(
            parse_chunk_layout(select_chunk_layout(&file, 1).unwrap(), 8)
                .unwrap()
                .1,
            8
        );
        assert!(select_chunk_layout(&file, 0).is_err());
        assert!(select_chunk_layout(&json!({"secondaryLayout":null}), 0).is_err());
    }

    #[test]
    fn chunk_lookup_decodes_progressive_and_legacy_layouts() {
        let mut value = json!({"tableId":1,"tableVersion":2,"chunkSize":524288,"stripeSize":200});
        assert_eq!(parse_chunk_layout(&value, 8).unwrap().1, 8);
        value["stripeQuotaChunks"] = json!(8);
        value["stripeGrowthFactor"] = json!(4);
        for (chunk, slot) in [
            (7, 0),
            (8, 1),
            (31, 3),
            (32, 4),
            (127, 15),
            (128, 16),
            (511, 63),
            (512, 64),
            (1599, 199),
            (1600, 0),
        ] {
            assert_eq!(parse_chunk_layout(&value, chunk).unwrap().1, slot);
        }
        value["stripeQuotaChunks"] = json!(256);
        assert!(parse_chunk_layout(&value, 8).is_err());
        value["stripeQuotaChunks"] = json!(0);
        assert!(parse_chunk_layout(&value, 8).is_err());
        value["stripeGrowthFactor"] = json!(0);
        value["stripeSize"] = json!(0);
        assert!(parse_chunk_layout(&value, 8).is_err());
    }
}

// ---------------------------------------------------------------------------
// File topology & Blob explorer pages
// ---------------------------------------------------------------------------

/// Load the cluster auth tokens and a routing-info snapshot for live RPCs.
async fn inspection_context(
    state: &WrappedState,
    cluster_name: &str,
) -> Result<(hf3fs_client::RoutingInfo, String, String), String> {
    let cluster = state
        .app
        .get_cluster_by_name(cluster_name)
        .await
        .ok_or_else(|| format!("cluster '{cluster_name}' is not configured"))?;
    let (info, auth_token, meta_token) = {
        let cache = state.app.caches.read().await;
        let entry = cache.get(&cluster.name);
        (
            entry.and_then(|entry| entry.info.clone()),
            cluster.node_auth_token().to_string(),
            cluster.meta_token.clone(),
        )
    };
    let info = info.ok_or_else(|| {
        "routing info is not available yet; wait for the background refresh".to_string()
    })?;
    Ok((info, auth_token, meta_token))
}

async fn inspect_file_page_result(
    state: &WrappedState,
    cluster_name: &str,
    path_input: &str,
    offset_input: &str,
    track_input: &str,
) -> Result<crate::topology::FileDistribution, String> {
    let offset = if offset_input.trim().is_empty() {
        None
    } else {
        Some(
            views::chunks::parse_size(offset_input)
                .map_err(|error| format!("invalid offset '{offset_input}': {error}"))?,
        )
    };
    let track = if track_input.trim().is_empty() {
        None
    } else {
        Some(
            track_input
                .trim()
                .parse::<u16>()
                .map_err(|_| format!("invalid track '{track_input}'"))?,
        )
    };
    let (info, auth_token, meta_token) = inspection_context(state, cluster_name).await?;
    let clusters = state.app.list_clusters().await;
    let path = crate::topology::rewrite_mount_path(path_input, &clusters);
    crate::topology::distribute_file(
        &state.app.http,
        &auth_token,
        &meta_token,
        &info,
        &path,
        offset,
        track,
    )
    .await
}

async fn inspect_blob_page_result(
    state: &WrappedState,
    cluster_name: &str,
    blob_id_input: &str,
    chain_input: &str,
) -> Result<crate::topology::BlobInspection, String> {
    let chain_id = if chain_input.trim().is_empty() {
        None
    } else {
        Some(
            chain_input
                .trim()
                .parse::<u32>()
                .map_err(|_| format!("invalid chain id '{chain_input}'"))?,
        )
    };
    if !crate::topology::is_standard_chunk_id(blob_id_input) {
        return Err(format!(
            "invalid blob id '{blob_id_input}': expected a 16-byte dash-separated hex chunk id"
        ));
    }
    let (info, auth_token, meta_token) = inspection_context(state, cluster_name).await?;
    crate::topology::inspect_blob_by_id(
        &state.app.http,
        &auth_token,
        &meta_token,
        &info,
        blob_id_input,
        chain_id,
    )
    .await
}

/// `GET /{cluster}/file-topology` — file/chunk/blob topology at a byte offset.
pub async fn handle_file_topology(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Response {
    let rctx = build_simple_context(&state.app, &cookies, &state.base_path).await;
    let cluster_prefix = format!("{}/{}", state.base_path, cluster_name);
    let current_path = format!("{cluster_prefix}/file-topology");

    let path_input = params.get("path").cloned().unwrap_or_default();
    let offset_input = params.get("offset").cloned().unwrap_or_default();
    let track_input = params.get("track").cloned().unwrap_or_default();

    // Redirect a mount path that belongs to another configured cluster before
    // validating this cluster, preserving the jump-to-right-cluster flow.
    if !path_input.trim().is_empty() {
        let clusters = state.app.list_clusters().await;
        if let crate::mount_path::PathCluster::Other(target) =
            crate::mount_path::classify(&path_input, &cluster_name, &clusters)
        {
            return redirect_to_cluster_page(&state, &target, "file-topology", &params)
                .into_response();
        }
    }

    // Validate the cluster before rendering the form or issuing live RPCs.
    let cluster = match state.app.get_cluster_by_name(&cluster_name).await {
        Some(cluster) => cluster,
        None => {
            let ctx = make_ctx(
                "File Topology",
                "file_topology",
                Some(&cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                &state.base_path,
                &cluster_prefix,
            );
            return cluster_not_found_page(&ctx, &cluster_name, &state.base_path).into_response();
        }
    };
    let routing_status = routing_status_for(&state.app, &cluster.name).await;
    let space_info = {
        let cache = state.app.caches.read().await;
        cache
            .get(&cluster.name)
            .map(|entry| entry.space_info.clone())
            .unwrap_or_default()
    };
    let ctx = make_ctx(
        "File Topology",
        "file_topology",
        Some(&cluster_name),
        &rctx.cluster_list,
        routing_status,
        &current_path,
        &rctx,
        &state.base_path,
        &cluster_prefix,
    );

    let result = if path_input.trim().is_empty() {
        None
    } else {
        Some(
            inspect_file_page_result(
                &state,
                &cluster_name,
                &path_input,
                &offset_input,
                &track_input,
            )
            .await,
        )
    };
    Html(views::topology::file_topology_page(
        &ctx,
        &space_info,
        &path_input,
        &offset_input,
        &track_input,
        result.as_ref(),
    ))
    .into_response()
}

async fn blob_page_response(
    state: &WrappedState,
    cookies: &Cookies,
    cluster_name: &str,
    blob_id_input: &str,
    chain_input: &str,
) -> Html<String> {
    let rctx = build_simple_context(&state.app, cookies, &state.base_path).await;
    let cluster_prefix = format!("{}/{}", state.base_path, cluster_name);
    let current_path = format!("{cluster_prefix}/blob");

    // Validate the cluster before rendering the form or issuing live RPCs.
    let cluster = match state.app.get_cluster_by_name(cluster_name).await {
        Some(cluster) => cluster,
        None => {
            let ctx = make_ctx(
                "Blob Explorer",
                "blob",
                Some(cluster_name),
                &rctx.cluster_list,
                None,
                &current_path,
                &rctx,
                &state.base_path,
                &cluster_prefix,
            );
            return cluster_not_found_page(&ctx, cluster_name, &state.base_path);
        }
    };
    let routing_status = routing_status_for(&state.app, &cluster.name).await;
    let space_info = {
        let cache = state.app.caches.read().await;
        cache
            .get(&cluster.name)
            .map(|entry| entry.space_info.clone())
            .unwrap_or_default()
    };
    let ctx = make_ctx(
        "Blob Explorer",
        "blob",
        Some(cluster_name),
        &rctx.cluster_list,
        routing_status,
        &current_path,
        &rctx,
        &state.base_path,
        &cluster_prefix,
    );
    let result = if blob_id_input.trim().is_empty() {
        None
    } else {
        Some(inspect_blob_page_result(state, cluster_name, blob_id_input, chain_input).await)
    };
    Html(views::topology::blob_page(
        &ctx,
        &space_info,
        blob_id_input,
        chain_input,
        result.as_ref(),
    ))
}

/// `GET /{cluster}/blob?blob_id=&chain_id=` — blob explorer form + result.
pub async fn handle_blob(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path(cluster_name): Path<String>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let blob_id_input = params.get("blob_id").cloned().unwrap_or_default();
    let chain_input = params.get("chain_id").cloned().unwrap_or_default();
    blob_page_response(
        &state,
        &cookies,
        &cluster_name,
        &blob_id_input,
        &chain_input,
    )
    .await
}

/// `GET /{cluster}/blob/{blob_id}` — blob explorer for one chunk id.
pub async fn handle_blob_detail(
    State(state): State<Arc<WrappedState>>,
    cookies: Cookies,
    Path((cluster_name, blob_id)): Path<(String, String)>,
    Query(params): Query<HashMap<String, String>>,
) -> Html<String> {
    let chain_input = params.get("chain_id").cloned().unwrap_or_default();
    blob_page_response(&state, &cookies, &cluster_name, &blob_id, &chain_input).await
}
