#![recursion_limit = "1024"]

#[global_allocator]
static GLOBAL: tikv_jemallocator::Jemalloc = tikv_jemallocator::Jemalloc;

mod api;
mod chain_health;
mod components;
mod context;
mod disk_alerts;
mod handlers;
mod meta_config;
mod mount_path;
mod qos_config;
mod sso;
mod state;
mod topology;
mod views;

use axum::response::{IntoResponse, Redirect};
use axum::routing::{get, post};
use axum::Router;
use clap::Parser;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::Duration;
use tower_cookies::CookieManagerLayer;
use tower_http::compression::{CompressionLayer, CompressionLevel};

use context::WrappedState;
use handlers::*;
use state::AppState;

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

#[derive(Parser)]
#[command(name = "hf3fs-webui", about = "3FS Web Management UI", version)]
struct Args {
    /// Listen address (e.g. "0.0.0.0:8080")
    #[arg(long, default_value = "0.0.0.0:8080")]
    listen: String,

    /// Data directory for SQLite database and config.toml
    #[arg(long)]
    data_dir: String,

    /// Base URL path prefix when deployed behind a reverse proxy.
    /// E.g. "/3fs/webui" for URLs like /3fs/webui/nodes
    #[arg(long, default_value = "")]
    base_path: String,
}

/// Standalone fallback used by the outer (non-nested) router, where axum's
/// handler state inference does not apply.
async fn not_found_with_state(
    state: Arc<WrappedState>,
    uri: axum::http::Uri,
) -> axum::response::Response {
    handle_404(axum::extract::State(state), uri)
        .await
        .into_response()
}

// ---------------------------------------------------------------------------
// Vendored RapiDoc assets
// ---------------------------------------------------------------------------

/// RapiDoc browser bundle, embedded at compile time so the API reference page
/// works offline. Version/license/hash are documented in
/// `assets/RAPIDOC-NOTICE.md`.
const RAPIDOC_JS: &[u8] = include_bytes!("../assets/rapidoc-min.js");
const RAPIDOC_LICENSE: &[u8] = include_bytes!("../assets/rapidoc-min.js.LICENSE.txt");

/// Page shell for the RapiDoc API reference, mounted at `/api-docs/`.
fn rapidoc_html(base_path: &str) -> String {
    let spec_url = components::html_escape(&format!("{base_path}/api-docs/openapi.json"));
    let js_url = components::html_escape(&format!("{base_path}/api-docs/rapidoc-min.js"));
    format!(
        r##"<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>3FS WebUI API</title>
<style>html,body{{margin:0;height:100%}}rapi-doc{{display:block;height:100%}}</style>
</head>
<body>
<rapi-doc
  spec-url="{spec_url}"
  show-header="true"
  show-info="true"
  show-components="true"
  allow-try="true"
  allow-authentication="true"
  allow-server-selection="true"
  persist-auth="true"
  sort-tags="true"
  sort-endpoints-by="path"
  show-method-in-nav-bar="as-colored-block"
  default-schema-tab="schema"
  schema-style="table"
  schema-description-expanded="true"
  schema-expand-level="2"
  regular-font="'Inter','Segoe UI',system-ui,-apple-system,sans-serif"
  mono-font="'JetBrains Mono','SFMono-Regular',Menlo,Consolas,monospace"
  theme="light"
  primary-color="#2563eb"
  bg-color="#f8fafc"
  text-color="#0f172a"
  header-color="#ffffff"
  nav-bg-color="#ffffff"
  nav-text-color="#334155"
  nav-hover-bg-color="#eef4ff"
  nav-hover-text-color="#2563eb"
  info-bg-color="#ffffff"
></rapi-doc>
<script type="module" src="{js_url}"></script>
</body>
</html>
"##
    )
}

/// Serve the embedded RapiDoc bundle with a long-lived cache header.
async fn rapidoc_js() -> axum::response::Response {
    use axum::http::header;
    axum::response::Response::builder()
        .header(
            header::CONTENT_TYPE,
            "application/javascript; charset=utf-8",
        )
        .header(header::CACHE_CONTROL, "public, max-age=86400")
        .body(axum::body::Body::from(RAPIDOC_JS))
        .unwrap_or_else(|_| axum::http::StatusCode::INTERNAL_SERVER_ERROR.into_response())
}

async fn rapidoc_license() -> axum::response::Response {
    use axum::http::header;
    (
        [
            (header::CONTENT_TYPE, "text/plain; charset=utf-8"),
            (header::CACHE_CONTROL, "public, max-age=86400"),
        ],
        RAPIDOC_LICENSE,
    )
        .into_response()
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

#[tokio::main]
async fn main() {
    let args = Args::parse();

    let app_state = AppState::new(&args.data_dir).await;

    // Normalize base_path: strip trailing slash, ensure leading slash if non-empty.
    let base_path = args.base_path.trim_end_matches('/').to_string();

    // Load initial refresh interval from config (default 3 seconds)
    let initial_interval = app_state.get_refresh_interval_secs().await;
    let refresh_interval = Arc::new(AtomicU64::new(initial_interval));

    let api_tokens = app_state.get_api_tokens().await;
    if !api_tokens.is_empty() && !app_state.sso.enabled() {
        eprintln!(
            "[INFO] API token gate: {} static token(s) configured for /api/*",
            api_tokens.len()
        );
    }

    let state = Arc::new(WrappedState {
        app: app_state,
        base_path,
        refresh_interval_secs: refresh_interval,
        api_tokens,
    });

    // Start after persisted versions have been loaded into the cache. Cleanup
    // runs even when there are no clusters or routing-info refreshes fail.
    let cleanup_state = Arc::clone(&state);
    tokio::spawn(async move {
        cleanup_state.app.run_chain_history_cleanup().await;
    });

    // Initial refresh for all clusters.
    state.app.refresh_all_clusters().await;

    // Spawn background refresh task.
    let bg_state = Arc::clone(&state);
    tokio::spawn(async move {
        loop {
            let interval_secs = bg_state.refresh_interval_secs.load(Ordering::Relaxed);
            tokio::time::sleep(Duration::from_secs(interval_secs)).await;
            bg_state.app.refresh_all_clusters().await;
        }
    });

    // Validate that the configured OIDC callback path matches this
    // deployment's base path, so a login cannot end in a 404.
    if let Err(err) = state.app.sso.validate_deployment(&state.base_path) {
        eprintln!("Error: {err}");
        std::process::exit(1);
    }
    let sso_enabled = state.app.sso.enabled();
    eprintln!(
        "[INFO] SSO gate: {}",
        if sso_enabled { "enabled" } else { "disabled" }
    );

    let inner = Router::new()
        // ── Global routes (no cluster context) ──────────────────
        .route("/", get(handle_dashboard_global))
        .route("/dashboard", get(handle_dashboard_global))
        // Settings (clusters + refresh interval)
        .route("/settings", get(handle_settings))
        .route("/settings/update", post(handle_settings_update))
        .route(
            "/settings/clusters/add",
            get(handle_cluster_add_form).post(handle_cluster_add),
        )
        .route(
            "/settings/clusters/{name}/edit",
            get(handle_cluster_edit_form).post(handle_cluster_edit),
        )
        .route(
            "/settings/clusters/{name}/delete",
            post(handle_cluster_delete),
        )
        // API (gated behind require_api_token when SSO is disabled and api_tokens are configured)
        .merge(
            Router::new()
                .route("/api/refresh", post(handle_refresh))
                .route("/api/disk-alerts", get(handle_disk_alerts))
                .route("/api/chunk-check", get(handle_chunk_check))
                .layer(axum::middleware::from_fn_with_state(
                    Arc::clone(&state),
                    api::require_api_token,
                )),
        )
        // ── SSO / OIDC (must stay reachable without a session) ──
        .route("/callback", get(handle_sso_callback))
        .route("/sso/login", get(handle_sso_login))
        .route("/sso/logout", post(handle_sso_logout))
        // ── Cluster-scoped routes: /{cluster_name}/... ──────────
        .route("/{cluster_name}", get(handle_cluster_root_redirect))
        .route("/{cluster_name}/nodes", get(handle_nodes))
        .route("/{cluster_name}/nodes/{id}", get(handle_node_detail))
        .route("/{cluster_name}/targets", get(handle_targets))
        .route("/{cluster_name}/targets/{id}", get(handle_target_detail))
        .route("/{cluster_name}/chains", get(handle_chains))
        .route("/{cluster_name}/chains/{id}", get(handle_chain_detail))
        .route("/{cluster_name}/chain-tables", get(handle_chain_tables))
        .route(
            "/{cluster_name}/chain-lookup",
            get(handle_chain_lookup_redirect),
        )
        .route("/{cluster_name}/ec-mappings", get(handle_ec_mappings))
        .route(
            "/{cluster_name}/ec-mappings/{id}",
            get(handle_ec_mapping_detail),
        )
        .route(
            "/{cluster_name}/ec-mappings/{id}/space",
            get(handle_ec_mapping_space),
        )
        .route("/{cluster_name}/clients", get(handle_clients))
        .route("/{cluster_name}/storages", get(handle_storages))
        .route("/{cluster_name}/storages/{id}", get(handle_storage_detail))
        .route("/{cluster_name}/configs", get(handle_configs))
        .route(
            "/{cluster_name}/configs/{node_type}/{version}",
            get(handle_config_detail),
        )
        .route("/{cluster_name}/gc", get(handle_gc))
        .route("/{cluster_name}/gc/{id}", get(handle_gc_detail))
        .route(
            "/{cluster_name}/gc-chain/{chain_id}",
            get(handle_gc_chain_detail),
        )
        .route(
            "/{cluster_name}/gc/{gc_id}/disk/{storage_node_id}/{disk_index}",
            get(handle_gc_disk_detail),
        )
        .route("/{cluster_name}/chunks", get(handle_chunks))
        .route("/{cluster_name}/file-topology", get(handle_file_topology))
        .route("/{cluster_name}/blob", get(handle_blob))
        .route("/{cluster_name}/blob/{blob_id}", get(handle_blob_detail))
        .fallback(handle_404)
        .with_state(Arc::clone(&state));

    // Read-only JSON API for agents / scripts: /api/v1/...
    let (api_router, api_document) = api::router(Arc::clone(&state));
    let inner = inner.merge(api_router);

    // OpenAPI documentation:
    // * `/api/v1/openapi.json` — authenticated machine-readable document
    //   (registered inside `api::router`),
    // * `/api-docs/` — self-hosted RapiDoc page (alias `/openapi`) rendering
    //   the same document. The RapiDoc bundle is embedded into the binary so
    //   the page works without internet access (see `assets/RAPIDOC-NOTICE.md`),
    // * `/api-docs/openapi.json` — the document for the RapiDoc page.
    // The pages follow the deployment's normal UI auth policy.
    let docs_spec_route = "/api-docs/openapi.json";
    let docs_document = Arc::clone(&api_document);
    let docs_spec = get(move || {
        let document = Arc::clone(&docs_document);
        async move { axum::Json((*document).clone()) }
    });
    let docs_html = rapidoc_html(&state.base_path);
    let docs_page = get(move || {
        let html = docs_html.clone();
        async move { axum::response::Html(html) }
    });
    let docs_redirect_target = format!("{}/api-docs/", state.base_path);
    let docs_redirect = {
        let target = docs_redirect_target.clone();
        get(move || {
            let target = target.clone();
            async move { Redirect::to(&target) }
        })
    };
    let inner = inner
        .merge(
            Router::new()
                .route(docs_spec_route, docs_spec)
                .route("/api-docs", docs_redirect)
                .route("/api-docs/", docs_page)
                .route("/api-docs/rapidoc-min.js", get(rapidoc_js))
                .route("/api-docs/rapidoc-min.js.LICENSE.txt", get(rapidoc_license)),
        )
        .route(
            "/openapi",
            get(move || {
                let target = docs_redirect_target.clone();
                async move { Redirect::to(&target) }
            }),
        );

    // If a base path is configured, nest the router under it. A request for
    // the bare `<base-path>/` reaches the outer fallback (axum matches a
    // nested router against an empty remaining path), so redirect it to the
    // dashboard. `<base-path>/` is also the registered post-logout URI.
    let app = if args.base_path.is_empty() {
        inner
    } else {
        let base = args.base_path.clone();
        let fallback_state = Arc::clone(&state);
        Router::new()
            .nest(&args.base_path, inner)
            .fallback(move |uri: axum::http::Uri| {
                let base = base.clone();
                let st = Arc::clone(&fallback_state);
                async move {
                    if uri.path() == format!("{base}/") {
                        return Redirect::to(&format!("{base}/dashboard")).into_response();
                    }
                    not_found_with_state(st, uri).await
                }
            })
    };

    // Gate every route behind SSO when `[auth.sso] enabled = true`, including
    // the fallback. The middleware itself lets the callback and SSO entry
    // points through. It sits outside the router so requests that fall through
    // to the outer 404 handler are gated as well.
    let app = if sso_enabled {
        app.layer(axum::middleware::from_fn_with_state(
            Arc::clone(&state),
            sso::require_sso,
        ))
    } else {
        app
    };
    // Compress responses with the best encoding the client advertises:
    // zstd when supported, then brotli, then gzip. The default predicate skips
    // bodies below 32 bytes and content types that do not benefit (images,
    // SSE, gRPC). A reverse proxy that already compressed the response is left
    // alone because the layer only adds `Content-Encoding` to identity bodies.
    // Level 6 keeps brotli/zstd clearly smaller than gzip without the CPU cost
    // of the codecs' maximum levels.
    let app = app.layer(
        CompressionLayer::new()
            .gzip(true)
            .br(true)
            .zstd(true)
            .quality(CompressionLevel::Precise(6)),
    );
    // Cookie manager must be the outermost layer so the SSO middleware and
    // every handler see the cookie jar.
    let app = app.layer(CookieManagerLayer::new());

    let listener = tokio::net::TcpListener::bind(&args.listen)
        .await
        .unwrap_or_else(|e| {
            eprintln!("Error: failed to bind to {}: {e}", args.listen);
            std::process::exit(1);
        });

    eprintln!("hf3fs-webui listening on {}", args.listen);
    axum::serve(listener, app).await.unwrap_or_else(|e| {
        eprintln!("Error: server failed: {e}");
        std::process::exit(1);
    });
}
