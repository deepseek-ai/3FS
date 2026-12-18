//! Shared response models for the JSON API.
//!
//! These types are the canonical models behind the utoipa-generated OpenAPI
//! document (`/api/v1/openapi.json`) and the self-hosted RapiDoc page
//! (`/api-docs/`).
//! Handlers return them directly so the schema can never drift from the
//! serialized response.

use serde::Serialize;
use utoipa::ToSchema;

use crate::state::{CachedClusterData, ClusterInfo};

use super::STALE_AFTER_SECS;

/// Error envelope of every failed API request.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ErrorBody {
    /// Stable machine-readable code, e.g. `bad_request`, `not_found`,
    /// `unavailable`, `upstream_error`, `internal_error`.
    pub error: String,
    /// Human-readable explanation.
    pub message: String,
}

/// Freshness of the cached routing-info snapshot.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct RoutingStatus {
    /// `routingInfoVersion` of the cached snapshot (0 when unavailable).
    pub version: u64,
    /// Local time this routing-info version was first observed.
    pub version_since: String,
    /// Local time of the last successful refresh (`""` when never successful).
    pub last_success_at: String,
    /// Local time of the last refresh attempt (success or failure).
    pub last_attempt_at: String,
    /// Error of the most recent failed refresh, cleared on success.
    pub last_error: Option<String>,
    /// True when the last success is older than 30 seconds (or never happened).
    pub stale: bool,
    /// Seconds since the last successful refresh.
    pub age_seconds: Option<u64>,
    /// Whether a cached routing-info snapshot exists.
    pub available: bool,
    /// Whether mgmtd reported the cluster as bootstrapping.
    pub bootstrapping: bool,
}

/// Cluster envelope carried by every cluster-scoped response.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct Meta {
    pub cluster: String,
    pub is_test: bool,
    /// Server local time when the response was built (no timezone).
    pub generated_at: String,
    /// Routing-freshness information; `null` when the cluster was never polled.
    pub routing: Option<RoutingStatus>,
}

/// Build the typed [`Meta`] object from the cached cluster state.
pub fn meta(cluster: &ClusterInfo, entry: Option<&CachedClusterData>) -> Meta {
    let routing = entry.map(|entry| {
        let stale = entry
            .last_success
            .map(|t| t.elapsed() > std::time::Duration::from_secs(STALE_AFTER_SECS))
            .unwrap_or(true);
        RoutingStatus {
            version: entry
                .info
                .as_ref()
                .map(|info| info.routing_info_version)
                .unwrap_or(0),
            version_since: entry.version_since.clone(),
            last_success_at: entry.last_success_str.clone(),
            last_attempt_at: entry.last_attempt.clone(),
            last_error: entry.last_error.clone(),
            stale,
            age_seconds: entry.last_success.map(|t| t.elapsed().as_secs()),
            available: entry.info.is_some(),
            bootstrapping: entry
                .info
                .as_ref()
                .map(|info| info.bootstrapping)
                .unwrap_or(false),
        }
    });
    Meta {
        cluster: cluster.name.clone(),
        is_test: cluster.is_test,
        generated_at: super::now_string(),
        routing,
    }
}
