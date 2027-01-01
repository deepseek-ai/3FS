//! Read-only JSON API (`/api/v1/...`) exposing everything the WebUI pages show.
//!
//! Every endpoint is gated by the same authentication layer as the rest of the
//! WebUI (SSO session cookie or `Authorization: Bearer <PAT/access token>` when
//! `[auth.sso] enabled = true`). The handlers are mounted under `/api/`, which
//! is the path prefix the SSO middleware answers with JSON `401` instead of a
//! login redirect.
//!
//! Conventions (kept identical across all resources; every handler annotates
//! them for the utoipa-generated OpenAPI document):
//!
//! * JSON keys are `snake_case` (`node_id`, `used_size_bytes`, ...). The raw
//!   payload of `/routing-info` and raw RPC JSON passed through by the chunk
//!   endpoints keep mgmtd's wire `camelCase` keys.
//! * Enum values are the mgmtd wire strings (`HEARTBEAT_CONNECTED`,
//!   `SYNCING`, `JERASURE_RS_CAUCHY`, ...).
//! * Sizes are raw byte numbers with a `Bytes` suffix; percentages are `f64`
//!   in `0..=100` with a `Pct` suffix.
//! * Timestamps are the WebUI's producer-local `"YYYY-MM-DD HH:MM:SS"` strings
//!   (no timezone) unless the field name says otherwise.
//! * Cluster-scoped responses carry a `meta` object with the cluster name,
//!   generation time and routing-info freshness (`routing.version`,
//!   `routing.lastSuccessAt`, `routing.lastError`, `routing.stale`, ...).
//! * List responses carry `total`/`offset`/`limit` next to `items`; they are
//!   paginated server-side and filtered by resource-specific query parameters.
//! * Errors are `{"error": "<code>", "message": "..."}` with `400`, `404`,
//!   `409`, `503` or `500`, and responses are never cached.
//! * `GET /api/v1/metrics` is Prometheus text exposition format 0.0.4 of the
//!   same cached cluster health as `/api/v1/clusters` (no live mgmtd RPCs).
//!
//! The routing-info snapshot is refreshed in the background every
//! `refresh_interval_secs` (default 3s); API handlers never trigger RPCs to
//! mgmtd except where noted (configs, chunk queries).

use std::collections::HashMap;
use std::sync::Arc;

use axum::extract::{Request, State};
use axum::http::{header, StatusCode};
use axum::middleware::{from_fn_with_state, Next};
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::{Json, Router};
use serde_json::{json, Value};
use utoipa_axum::router::OpenApiRouter;

use crate::context::WrappedState;
use crate::state::{CachedClusterData, ClusterInfo};

pub mod chains;
pub mod chunks;
pub mod clients;
pub mod configs;
pub mod dto;
pub mod ec;
pub mod gc;
pub mod global;
pub mod metrics;
pub mod nodes;
pub mod openapi;
pub mod schemas;
pub mod storages;
pub mod targets;
pub mod topology;

/// Default page size for list endpoints when `limit` is not supplied.
pub const DEFAULT_LIMIT: usize = 200;
/// Hard upper bound for `limit`.
pub const MAX_LIMIT: usize = 2000;
/// Routing info is treated as stale after this long without a successful refresh.
pub const STALE_AFTER_SECS: u64 = 30;

// ---------------------------------------------------------------------------
// Result / error type
// ---------------------------------------------------------------------------

/// API error rendered as `{"error": code, "message": message}`.
#[derive(Debug)]
pub struct ApiError {
    pub status: StatusCode,
    pub code: &'static str,
    pub message: String,
}

impl ApiError {
    pub fn bad_request(message: impl Into<String>) -> Self {
        Self {
            status: StatusCode::BAD_REQUEST,
            code: "bad_request",
            message: message.into(),
        }
    }

    pub fn not_found(message: impl Into<String>) -> Self {
        Self {
            status: StatusCode::NOT_FOUND,
            code: "not_found",
            message: message.into(),
        }
    }

    /// The information exists but is not available yet (e.g. routing info has
    /// never been fetched successfully). The message includes the last error.
    pub fn unavailable(message: impl Into<String>) -> Self {
        Self {
            status: StatusCode::SERVICE_UNAVAILABLE,
            code: "unavailable",
            message: message.into(),
        }
    }

    pub fn internal(message: impl Into<String>) -> Self {
        Self {
            status: StatusCode::INTERNAL_SERVER_ERROR,
            code: "internal_error",
            message: message.into(),
        }
    }

    /// A downstream RPC (meta / storage / mgmtd) failed while serving the
    /// request; the WebUI itself is healthy.
    pub fn bad_gateway(message: impl Into<String>) -> Self {
        Self {
            status: StatusCode::BAD_GATEWAY,
            code: "upstream_error",
            message: message.into(),
        }
    }
}

impl IntoResponse for ApiError {
    fn into_response(self) -> Response {
        json_response_with_status(
            self.status,
            json!({"error": self.code, "message": self.message}),
        )
    }
}

/// Convenience alias used by every API handler.
pub type ApiResult = Result<Response, ApiError>;

/// Follow a full mount path to the cluster it names.
///
/// Path-input endpoints (`chunks/resolve`, `file-topology`) accept full mount
/// paths. When the path belongs to another configured cluster, the JSON API
/// answers `307 Temporary Redirect` with the equivalent endpoint on that
/// cluster (query string preserved), so clients that follow redirects get the
/// result without guessing. A path that does not name a configured cluster is
/// treated as a meta path.
pub async fn path_cluster_redirect(
    state: &WrappedState,
    selected_cluster: &str,
    path: &str,
    endpoint: &str,
    query: &HashMap<String, String>,
) -> Result<Option<Response>, ApiError> {
    let clusters = state.app.list_clusters().await;
    match crate::mount_path::classify(path, selected_cluster, &clusters) {
        crate::mount_path::PathCluster::Other(target) => {
            let query = url::form_urlencoded::Serializer::new(String::new())
                .extend_pairs(query.iter())
                .finish();
            let mut location = format!("{}/api/v1/clusters/{target}/{endpoint}", state.base_path);
            if !query.is_empty() {
                location.push('?');
                location.push_str(&query);
            }
            let message = format!(
                "path '{path}' belongs to cluster '{target}', not '{selected_cluster}'; retry at the redirect target"
            );
            let response = (
                StatusCode::TEMPORARY_REDIRECT,
                [
                    (header::LOCATION, location.clone()),
                    (header::CACHE_CONTROL, "no-store".to_string()),
                ],
                Json(json!({
                    "error": "cluster_mismatch",
                    "message": message,
                    "cluster": target,
                    "location": location,
                })),
            )
                .into_response();
            Ok(Some(response))
        }
        _ => Ok(None),
    }
}

// ---------------------------------------------------------------------------
// Responses
// ---------------------------------------------------------------------------

fn json_headers() -> [(header::HeaderName, &'static str); 2] {
    [
        (header::CONTENT_TYPE, "application/json; charset=utf-8"),
        (header::CACHE_CONTROL, "no-store"),
    ]
}

/// Serialize a JSON value with `application/json` and `Cache-Control: no-store`.
pub fn json_response(value: Value) -> Response {
    json_response_with_status(StatusCode::OK, value)
}

fn json_response_with_status(status: StatusCode, value: Value) -> Response {
    // The value is always built with serde_json, so serialization cannot fail.
    let body = value.to_string();
    (status, json_headers(), body).into_response()
}

/// Serialize a typed response model with `application/json` and
/// `Cache-Control: no-store`.
pub fn json_ok<T: serde::Serialize>(value: T) -> Response {
    match serde_json::to_value(value) {
        Ok(value) => json_response(value),
        Err(err) => {
            ApiError::internal(format!("failed to serialize response: {err}")).into_response()
        }
    }
}

// ---------------------------------------------------------------------------
// Router
// ---------------------------------------------------------------------------

/// All `/api/v1` routes together with the utoipa-generated OpenAPI document.
///
/// The returned router is already state-applied and wrapped with the optional
/// static-token gate. `main.rs` merges it into the application router and uses
/// the document for the self-hosted RapiDoc page (`assets/rapidoc-min.js`).
pub fn router(state: Arc<WrappedState>) -> (Router, Arc<utoipa::openapi::OpenApi>) {
    let api =
        OpenApiRouter::<Arc<WrappedState>>::with_openapi(openapi::base_document(&state.base_path))
            .merge(global::routes())
            .merge(metrics::routes())
            .merge(nodes::routes())
            .merge(storages::routes())
            .merge(targets::routes())
            .merge(chains::routes())
            .merge(ec::routes())
            .merge(clients::routes())
            .merge(configs::routes())
            .merge(gc::routes())
            .merge(chunks::routes())
            .merge(topology::routes());

    let (router, mut document) = api.with_state(Arc::clone(&state)).split_for_parts();
    openapi::add_document_path(&mut document);
    let document = Arc::new(document);

    // The document itself is served by the authenticated API; it is registered
    // here (after `split_for_parts`) because its content is only complete once
    // every module's paths have been merged.
    let spec_document = Arc::clone(&document);
    let spec_route = get(move || {
        let document = Arc::clone(&spec_document);
        async move { Json((*document).clone()) }
    });

    let router = router
        .route("/api/v1/openapi.json", spec_route)
        .layer(from_fn_with_state(Arc::clone(&state), require_api_token));

    (router, document)
}

// ---------------------------------------------------------------------------
// Optional static-token API auth
// ---------------------------------------------------------------------------

/// Middleware for the `/api/*` routes that enforces the optional static token
/// gate while SSO is disabled.
///
/// * SSO enabled: the outer `sso::require_sso` middleware has already
///   authenticated the request (session cookie or Logto bearer token), so this
///   middleware only forwards.
/// * SSO disabled and `[auth] api_tokens` / `HF3FS_WEBUI_API_TOKENS` empty: the
///   whole WebUI is public in that deployment, so API access follows the same
///   policy (no extra gate).
/// * SSO disabled and tokens configured: every API request must carry
///   `Authorization: Bearer <configured token>`.
pub async fn require_api_token(
    State(state): State<Arc<WrappedState>>,
    req: Request,
    next: Next,
) -> Response {
    if state.app.sso.enabled() || state.api_tokens.is_empty() {
        return next.run(req).await;
    }
    if let Some(token) = bearer_token(&req) {
        if state
            .api_tokens
            .iter()
            .any(|configured| constant_time_eq(configured.as_bytes(), token.as_bytes()))
        {
            return next.run(req).await;
        }
    }
    (
        StatusCode::UNAUTHORIZED,
        [
            (header::CONTENT_TYPE, "application/json; charset=utf-8"),
            (header::CACHE_CONTROL, "no-store"),
            (header::WWW_AUTHENTICATE, "Bearer"),
        ],
        r#"{"error":"unauthorized","message":"API bearer token required"}"#,
    )
        .into_response()
}

/// Constant-time byte-slice equality for token comparison.
fn constant_time_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff = 0u8;
    for (x, y) in a.iter().zip(b.iter()) {
        diff |= x ^ y;
    }
    diff == 0
}

/// Extract a bearer credential from an `Authorization` header.
fn bearer_token(req: &Request) -> Option<&str> {
    let value = req.headers().get(header::AUTHORIZATION)?.to_str().ok()?;
    let (scheme, token) = value.trim().split_once(' ')?;
    if scheme.eq_ignore_ascii_case("bearer") {
        let token = token.trim();
        if !token.is_empty() {
            return Some(token);
        }
    }
    None
}

// ---------------------------------------------------------------------------
// Cluster scope / snapshot helpers
// ---------------------------------------------------------------------------

/// Load a cluster from `config.toml`; unknown names are `404`.
pub async fn load_cluster(state: &WrappedState, name: &str) -> Result<ClusterInfo, ApiError> {
    state
        .app
        .get_cluster_by_name(name)
        .await
        .ok_or_else(|| ApiError::not_found(format!("cluster '{name}' not found")))
}

/// Run `f` with the cached data of a cluster under a short read lock and wrap
/// the produced JSON value into a response.
///
/// The closure must be synchronous (it may not await); this keeps the cache
/// read lock short and avoids holding it across RPCs.
pub async fn cluster_scope<T, F>(state: &WrappedState, name: &str, f: F) -> ApiResult
where
    T: serde::Serialize,
    F: FnOnce(&ClusterInfo, Option<&CachedClusterData>) -> Result<T, ApiError>,
{
    let cluster = load_cluster(state, name).await?;
    let value = {
        let cache = state.app.caches.read().await;
        let entry = cache.get(&cluster.name);
        f(&cluster, entry)?
    };
    Ok(json_ok(value))
}

/// The routing-info snapshot of a cluster, or `503` when it has never been
/// fetched successfully. The error message includes the last refresh error.
pub fn routing_info<'a>(
    entry: Option<&'a CachedClusterData>,
) -> Result<&'a hf3fs_client::RoutingInfo, ApiError> {
    match entry.and_then(|e| e.info.as_ref()) {
        Some(info) => Ok(info),
        None => {
            let detail = entry
                .and_then(|e| e.last_error.as_deref())
                .unwrap_or("routing info has not been fetched yet");
            Err(ApiError::unavailable(format!(
                "routing info not available for this cluster: {detail}"
            )))
        }
    }
}

/// Derived chain status index of a cluster snapshot, kept alongside the cached
/// routing info so list/detail requests do not recompute the EC groups.
pub fn chain_health<'a>(
    entry: Option<&'a CachedClusterData>,
) -> Result<&'a crate::chain_health::ChainHealth, ApiError> {
    entry
        .and_then(|entry| entry.chain_health())
        .ok_or_else(|| ApiError::unavailable("routing info not available for this cluster"))
}

/// Typed cluster envelope shared by every cluster-scoped response.
pub fn meta(cluster: &ClusterInfo, entry: Option<&CachedClusterData>) -> schemas::Meta {
    schemas::meta(cluster, entry)
}

/// Current local time in the same format the WebUI uses for samples.
pub fn now_string() -> String {
    chrono::Local::now().format("%Y-%m-%d %H:%M:%S").to_string()
}

// ---------------------------------------------------------------------------
// Pagination
// ---------------------------------------------------------------------------

/// `offset` / `limit` query parameters.
#[derive(Debug, Clone, Copy)]
pub struct Paging {
    pub offset: usize,
    pub limit: usize,
}

/// Parse `offset` / `limit` from query parameters.
///
/// `limit` defaults to [`DEFAULT_LIMIT`] and is clamped to [`MAX_LIMIT`];
/// `offset` defaults to 0. Invalid integers yield `400`.
pub fn paging(q: &HashMap<String, String>) -> Result<Paging, ApiError> {
    let offset = match q.get("offset") {
        Some(v) if !v.is_empty() => v
            .parse::<usize>()
            .map_err(|_| ApiError::bad_request(format!("invalid offset '{v}'")))?,
        _ => 0,
    };
    let limit = match q.get("limit") {
        Some(v) if !v.is_empty() => v
            .parse::<usize>()
            .map_err(|_| ApiError::bad_request(format!("invalid limit '{v}'")))?,
        _ => DEFAULT_LIMIT,
    };
    Ok(Paging {
        offset,
        limit: limit.clamp(1, MAX_LIMIT),
    })
}

/// Apply [`Paging`] to a vector, returning `(total_after_filters, page)`.
pub fn paginate<T>(mut items: Vec<T>, paging: Paging) -> (usize, Vec<T>) {
    let total = items.len();
    let start = paging.offset.min(total);
    let end = start.saturating_add(paging.limit).min(total);
    (total, items.drain(start..end).collect())
}

// ---------------------------------------------------------------------------
// Query parameter helpers
// ---------------------------------------------------------------------------

/// Parse an optional `u32` query parameter.
pub fn query_u32(q: &HashMap<String, String>, key: &str) -> Result<Option<u32>, ApiError> {
    match q.get(key).map(String::as_str) {
        Some(v) if !v.is_empty() => v
            .parse::<u32>()
            .map(Some)
            .map_err(|_| ApiError::bad_request(format!("invalid {key} '{v}'"))),
        _ => Ok(None),
    }
}

/// Parse an optional boolean query parameter (`true`/`1`/`yes` are true).
pub fn query_bool(q: &HashMap<String, String>, key: &str) -> Option<bool> {
    q.get(key)
        .map(|v| matches!(v.as_str(), "1" | "true" | "TRUE" | "yes" | "on"))
}

/// Non-empty trimmed text query parameter.
pub fn query_text<'a>(q: &'a HashMap<String, String>, key: &str) -> Option<&'a str> {
    q.get(key).map(|v| v.trim()).filter(|v| !v.is_empty())
}

/// Case-insensitive substring match used by text filters.
pub fn matches_ci(haystack: &str, needle: &str) -> bool {
    haystack.to_lowercase().contains(&needle.to_lowercase())
}

/// Parse a path id parameter with a human readable error.
pub fn path_id<T: std::str::FromStr>(raw: &str, what: &str) -> Result<T, ApiError> {
    raw.parse::<T>()
        .map_err(|_| ApiError::bad_request(format!("invalid {what} '{raw}'")))
}
