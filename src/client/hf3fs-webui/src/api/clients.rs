//! Clients API: cached mgmtd client-session list.
//!
//! Served entirely from the in-process cache (the `listClientSessions` snapshot
//! that the background refresher stores on `CachedClusterData`); no live RPC is
//! issued per request, exactly like the Clients page.

use std::cmp::Ordering;
use std::collections::HashMap;
use std::sync::Arc;

use axum::extract::{Path, Query, State};
use hf3fs_client::ClientSession;
use serde::Serialize;
use utoipa::ToSchema;

use crate::components;
use crate::context::WrappedState;

use super::dto::ReleaseVersionDto;
use super::schemas::{meta as meta_of, ErrorBody, Meta};
use super::{cluster_scope, paging, ApiResult, Paging};

/// One client-session row, as shown on the Clients page.
#[derive(Debug, Clone, Serialize, ToSchema)]
pub struct ClientSessionRow {
    pub client_id: String,
    pub client_start: String,
    /// The session start time (`ClientSession.start` on the wire).
    pub session_start: String,
    pub last_extend: String,
    pub config_version: u64,
    /// `MGMTD` … `META_CACHE_DIRECTORY`; lets a UI rebuild the config link.
    #[schema(value_type = String)]
    pub node_type: &'static str,
    pub universal_id: String,
    pub description: String,
    #[schema(value_type = String)]
    pub config_status: &'static str,
    pub release_version: ReleaseVersionDto,
}

/// `GET /api/v1/clusters/{cluster}/clients` response.
#[derive(Debug, Serialize, ToSchema)]
pub struct ClientsResponse {
    pub meta: Meta,
    /// Whether a `listClientSessions` snapshot has ever been cached. When
    /// `false`, `items` is empty and `bootstrapping` is `false`.
    pub available: bool,
    /// Whether mgmtd reported the cluster as bootstrapping.
    pub bootstrapping: bool,
    /// Number of sessions in the whole snapshot (before pagination).
    pub total: usize,
    pub items: Vec<ClientSessionRow>,
}

impl ClientSessionRow {
    fn new(session: &ClientSession) -> Self {
        Self {
            client_id: session.client_id.clone(),
            client_start: session.client_start.clone(),
            session_start: session.start.clone(),
            last_extend: session.last_extend.clone(),
            config_version: session.config_version,
            node_type: components::node_type_str(&session.node_type),
            universal_id: session.universal_id.clone(),
            description: session.description.clone(),
            config_status: components::config_status_str(&session.config_status),
            release_version: ReleaseVersionDto::new(&session.release_version),
        }
    }
}

/// Session comparator, identical to the Clients page's server-side sort:
///
/// 1. non-empty `universal_id` first, then `universal_id` ascending;
/// 2. among equal ids, non-empty `description` first, then `description`
///    ascending;
/// 3. `client_id` ascending as the final tie-break.
///
/// The sort is stable, so identical rows keep the cache order.
fn compare_sessions(a: &ClientSession, b: &ClientSession) -> Ordering {
    // Empty universal_id goes last.
    match (a.universal_id.is_empty(), b.universal_id.is_empty()) {
        (true, false) => return Ordering::Greater,
        (false, true) => return Ordering::Less,
        _ => {}
    }
    let uid_cmp = a.universal_id.cmp(&b.universal_id);
    if uid_cmp != Ordering::Equal {
        return uid_cmp;
    }
    let desc_cmp = match (a.description.is_empty(), b.description.is_empty()) {
        (true, false) => return Ordering::Greater,
        (false, true) => return Ordering::Less,
        _ => a.description.cmp(&b.description),
    };
    if desc_cmp != Ordering::Equal {
        return desc_cmp;
    }
    a.client_id.cmp(&b.client_id)
}

/// Sessions in display order (a sorted index, so the cache is not cloned).
fn sorted_sessions(sessions: &[ClientSession]) -> Vec<&ClientSession> {
    let mut sorted: Vec<&ClientSession> = sessions.iter().collect();
    sorted.sort_by(|a, b| compare_sessions(a, b));
    sorted
}

/// One page of the session list: `total` counts every session, while only the
/// requested slice is mapped into [`ClientSessionRow`]s.
///
/// The cache is never cloned: the sort produces a vector of `&ClientSession`
/// and only the page rows are materialized.
fn client_session_page(sessions: &[ClientSession], page: Paging) -> (usize, Vec<ClientSessionRow>) {
    let sorted = sorted_sessions(sessions);
    let total = sorted.len();
    let start = page.offset.min(total);
    let end = start.saturating_add(page.limit).min(total);
    let items = sorted[start..end]
        .iter()
        .map(|session| ClientSessionRow::new(session))
        .collect();
    (total, items)
}

/// `GET /api/v1/clusters/{cluster}/clients` — the cached `listClientSessions`
/// snapshot of a cluster.
///
/// `available` is `false` until the first `listClientSessions` snapshot has
/// been cached (then `items` is empty and `bootstrapping` is `false`).
///
/// Rows are sorted exactly like the Clients page: non-empty `universal_id`
/// first, then `universal_id`, `description` and `client_id` ascending (see
/// [`compare_sessions`]).
#[utoipa::path(
    get,
    path = "/api/v1/clusters/{cluster}/clients",
    tag = "Clients",
    summary = "Registered client sessions",
    description = "The cached `listClientSessions` snapshot of a cluster, exactly as the Clients page shows it. `available` is false until the first snapshot has been cached (then `items` is empty and `bootstrapping` is false). Rows are sorted like the Clients page: non-empty universal_id first, then universal_id, description and client_id ascending; only the requested offset/limit page is materialized while `total` counts every session. No live RPC is issued; the snapshot is refreshed by the background poller.",
    params(
        ("cluster" = String, Path, description = "Cluster name from config.toml."),
        ("offset" = Option<usize>, Query, description = "Zero-based session offset (default 0)."),
        ("limit" = Option<usize>, Query, description = "Page size (default 200, clamped to 1..=2000)."),
    ),
    responses(
        (status = 200, description = "One page of client sessions and metadata.", body = ClientsResponse),
        (status = 401, description = "Missing, invalid or expired credentials.", body = ErrorBody),
        (status = 404, description = "Unknown cluster.", body = ErrorBody),
    )
)]
pub async fn list(
    State(state): State<Arc<WrappedState>>,
    Path(cluster_name): Path<String>,
    Query(query): Query<HashMap<String, String>>,
) -> ApiResult {
    cluster_scope(&state, &cluster_name, |cluster, entry| {
        let page = paging(&query)?;
        let meta = meta_of(cluster, entry);
        let (available, bootstrapping, total, items) =
            match entry.and_then(|entry| entry.client_sessions.as_ref()) {
                Some(rsp) => {
                    let (total, items) = client_session_page(&rsp.sessions, page);
                    (true, rsp.bootstrapping, total, items)
                }
                None => (false, false, 0, Vec::new()),
            };
        Ok(ClientsResponse {
            meta,
            available,
            bootstrapping,
            total,
            items,
        })
    })
    .await
}

#[cfg(test)]
mod tests {
    use super::*;
    use hf3fs_client::ReleaseVersion;

    fn session(client_id: &str, universal_id: &str, description: &str) -> ClientSession {
        ClientSession {
            client_id: client_id.to_string(),
            universal_id: universal_id.to_string(),
            description: description.to_string(),
            release_version: ReleaseVersion::default(),
            ..Default::default()
        }
    }

    fn ids(sessions: Vec<ClientSession>) -> Vec<String> {
        sorted_sessions(&sessions)
            .into_iter()
            .map(|s| s.client_id.clone())
            .collect()
    }

    #[test]
    fn non_empty_universal_ids_come_first_then_ascending() {
        let sessions = vec![
            session("c1", "", "d"),
            session("c2", "zeta", ""),
            session("c3", "alpha", ""),
        ];
        assert_eq!(ids(sessions), vec!["c3", "c2", "c1"]);
    }

    #[test]
    fn description_and_client_id_break_ties() {
        let sessions = vec![
            session("b", "uid", ""),
            session("a", "uid", ""),
            session("c", "uid", "desc"),
            session("d", "zzz", ""),
        ];
        assert_eq!(ids(sessions), vec!["c", "a", "b", "d"]);
    }

    #[test]
    fn response_serializes_with_snake_case_keys() {
        let response = ClientsResponse {
            meta: Meta {
                cluster: "cluster".to_string(),
                is_test: false,
                generated_at: "2026-01-01 00:00:00".to_string(),
                routing: None,
            },
            available: true,
            bootstrapping: false,
            total: 1,
            items: vec![ClientSessionRow::new(&session("id", "uid", "desc"))],
        };
        let value = serde_json::to_value(response).expect("response serializes");
        assert_eq!(
            value,
            serde_json::json!({
                "meta": {
                    "cluster": "cluster",
                    "is_test": false,
                    "generated_at": "2026-01-01 00:00:00",
                    "routing": null,
                },
                "available": true,
                "bootstrapping": false,
                "total": 1,
                "items": [{
                    "client_id": "id",
                    "client_start": "",
                    "session_start": "",
                    "last_extend": "",
                    "config_version": 0,
                    "node_type": "CLIENT",
                    "universal_id": "uid",
                    "description": "desc",
                    "config_status": "UNKNOWN",
                    "release_version": {
                        "major_version": 0,
                        "minor_version": 0,
                        "patch_version": 0,
                        "commit_hash_short": 0,
                        "build_time_in_seconds": 0,
                        "build_pipeline_id": 0,
                        "display": "0.0.0-0-00000000",
                    },
                }],
            })
        );
    }

    #[test]
    fn openapi_document_registers_the_path_and_typed_body() {
        let (_, document) = routes().split_for_parts();
        let json = serde_json::to_value(&document).expect("document serializes");
        assert!(
            json["components"]["schemas"]["ClientsResponse"].is_object(),
            "missing ClientsResponse schema"
        );
        assert!(
            json["components"]["schemas"]["ClientSessionRow"].is_object(),
            "missing ClientSessionRow schema"
        );
        let row_properties = &json["components"]["schemas"]["ClientSessionRow"]["properties"];
        for name in [
            "client_id",
            "client_start",
            "session_start",
            "last_extend",
            "config_version",
            "node_type",
            "universal_id",
            "config_status",
            "release_version",
        ] {
            assert!(row_properties[name].is_object(), "schema property {name}");
        }
        let list = &json["paths"]["/api/v1/clusters/{cluster}/clients"]["get"];
        assert_eq!(list["tags"][0], "Clients");
        assert_eq!(
            list["responses"]["200"]["content"]["application/json"]["schema"]["$ref"],
            "#/components/schemas/ClientsResponse"
        );
        let params: Vec<&str> = list["parameters"]
            .as_array()
            .expect("parameters")
            .iter()
            .map(|param| param["name"].as_str().expect("name"))
            .collect();
        assert_eq!(params, vec!["cluster", "offset", "limit"]);
    }

    #[test]
    fn paging_slices_after_sorting_but_total_counts_every_session() {
        let sessions = vec![
            session("c1", "", "d"),
            session("c2", "zeta", ""),
            session("c3", "alpha", ""),
        ];
        let page = Paging {
            offset: 0,
            limit: 2,
        };
        let (total, items) = client_session_page(&sessions, page);
        assert_eq!(total, 3);
        let ids: Vec<&str> = items.iter().map(|row| row.client_id.as_str()).collect();
        assert_eq!(ids, vec!["c3", "c2"]);

        let second = Paging {
            offset: 2,
            limit: 2,
        };
        let (total, items) = client_session_page(&sessions, second);
        assert_eq!(total, 3);
        assert_eq!(items.len(), 1);
        assert_eq!(items[0].client_id, "c1");

        // Offset past the end yields an empty page but the full total.
        let past_end = Paging {
            offset: 99,
            limit: 200,
        };
        let (total, items) = client_session_page(&sessions, past_end);
        assert_eq!(total, 3);
        assert!(items.is_empty());
    }

    #[test]
    fn page_size_defaults_to_the_shared_default_limit() {
        let sessions: Vec<ClientSession> = (0..250)
            .map(|index| session(&format!("c{index:03}"), "", ""))
            .collect();
        let page = paging(&HashMap::new()).expect("default paging");
        assert_eq!(page.offset, 0);
        assert_eq!(page.limit, super::super::DEFAULT_LIMIT);
        let (total, items) = client_session_page(&sessions, page);
        assert_eq!(total, 250);
        assert_eq!(items.len(), super::super::DEFAULT_LIMIT);
    }

    #[test]
    fn rows_carry_the_wire_strings_and_formatted_release() {
        let row = ClientSessionRow::new(&session("id", "uid", "desc"));
        assert_eq!(row.node_type, "CLIENT");
        assert_eq!(row.config_status, "UNKNOWN");
        assert_eq!(row.release_version.display, "0.0.0-0-00000000");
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
    utoipa_axum::router::OpenApiRouter::new().routes(routes!(list))
}
