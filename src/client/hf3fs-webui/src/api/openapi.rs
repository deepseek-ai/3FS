//! The utoipa-generated OpenAPI document.
//!
//! The API surface is described by `#[utoipa::path]` attributes on the
//! handlers in this module tree and by `#[derive(ToSchema)]` on the response
//! models. [`crate::api::router`] collects those paths with `utoipa-axum` and
//! this module adds the document-level metadata (info, tags, bearer auth,
//! server base path and the self-describing `/api/v1/openapi.json` operation).
//!
//! The document is served by:
//! * `GET /api/v1/openapi.json` — the authenticated machine-readable API,
//! * `GET /api-docs/openapi.json` — the same document for the self-hosted
//!   RapiDoc page (`/api-docs/`, alias `/openapi`), which is gated like every
//!   other page. The RapiDoc bundle is embedded in the binary.

use utoipa::openapi::path::{OperationBuilder, PathItem};
use utoipa::openapi::response::ResponseBuilder;
use utoipa::openapi::security::{HttpAuthScheme, HttpBuilder, SecurityScheme};
use utoipa::openapi::HttpMethod;
use utoipa::openapi::{OpenApi, Server};
use utoipa::OpenApi as OpenApiTrait;

/// Document-level metadata. Paths and schemas are added by
/// [`crate::api::router`] from the handler annotations.
#[derive(OpenApiTrait)]
#[openapi(
    info(
        title = "3FS WebUI API",
        description = "Read-only JSON API exposing the information shown by every 3FS WebUI page. \
                       All endpoints require the same authentication as the WebUI: an SSO session \
                       cookie, or `Authorization: Bearer <personal access token>` when \
                       `[auth.sso] enabled = true` and `bearer_auth = true`. When SSO is disabled \
                       and `[auth] api_tokens` (or `HF3FS_WEBUI_API_TOKENS`) is configured, every \
                       `/api/v1` request requires `Authorization: Bearer <static token>`. \
                       Unauthenticated API requests return JSON 401 instead of a login redirect. \
                       Data is served from the WebUI's cached routing-info / space / chunk-engine \
                       / GC snapshots unless the operation description says it performs live RPCs \
                       (configs, chunk queries and file/blob topology inspection).",
        license(name = "MIT"),
    ),
    tags(
        (name = "Global", description = "Cluster list, health, Prometheus metrics, disk alerts and this document."),
        (name = "Routing info", description = "The raw cached routing-info snapshot."),
        (name = "Nodes", description = "Nodes of a cluster and node detail."),
        (name = "Storages", description = "Storage nodes, disks and chunk-engine usage."),
        (name = "Targets", description = "Storage targets and their chains."),
        (name = "Chains", description = "Chains, chain tables, chain lookup and version history."),
        (name = "EC mappings", description = "CR/EC mappings and bucket-space analysis."),
        (name = "Clients", description = "Registered client sessions."),
        (name = "Configs", description = "Config versions, status and content (live mgmtd RPCs)."),
        (name = "GC", description = "GC worker, disk and chain scan state."),
        (name = "Chunks", description = "On-demand chunk lookups (live meta/storage RPCs)."),
        (name = "Topology", description = "File → layout → chunk → chain → blob topology and blob chunk/EC placement (live meta/storage RPCs)."),
    ),
    security(("bearerAuth" = [])),
)]
pub struct BaseDoc;

/// Build the document skeleton for a deployment with the given base path.
pub fn base_document(base_path: &str) -> OpenApi {
    let mut document = BaseDoc::openapi();
    // RapiDoc resolves request URLs against the first server URL. Omit it for
    // deployments mounted at the origin root so requests target the current
    // origin (an empty string would be resolved relative to the `/api-docs/`
    // page directory).
    if !base_path.is_empty() {
        document.servers = Some(vec![Server::new(base_path)]);
    }
    if let Some(components) = document.components.as_mut() {
        components.security_schemes.insert(
            "bearerAuth".to_string(),
            SecurityScheme::Http(
                HttpBuilder::new()
                    .scheme(HttpAuthScheme::Bearer)
                    .bearer_format("JWT or PAT")
                    .description(Some(
                        "Logto personal access token (`pat_...`) or an exchanged access token, \
                         or a static `[auth] api_tokens` token when SSO is disabled.",
                    ))
                    .build(),
            )
            .into(),
        );
        components.security_schemes.insert(
            "ssoCookie".to_string(),
            SecurityScheme::ApiKey(utoipa::openapi::security::ApiKey::Cookie(
                utoipa::openapi::security::ApiKeyValue::with_description(
                    crate::sso::SESSION_COOKIE,
                    "Browser SSO session cookie (set by the login flow; not used by scripts).",
                ),
            ))
            .into(),
        );
    }
    document
}

/// Add the `GET /api/v1/openapi.json` operation to the document.
pub fn add_document_path(document: &mut OpenApi) {
    let operation = OperationBuilder::new()
        .tag("Global")
        .summary(Some("This OpenAPI document"))
        .description(Some(
            "utoipa-generated OpenAPI 3.1 description of every /api/v1 endpoint.",
        ))
        .response(
            "200",
            ResponseBuilder::new()
                .description("OpenAPI document")
                .content(
                    "application/json",
                    utoipa::openapi::content::Content::new(Some(utoipa::openapi::RefOr::T(
                        utoipa::openapi::schema::Schema::Object(
                            utoipa::openapi::schema::Object::new(),
                        ),
                    ))),
                )
                .build(),
        )
        .build();
    document.paths.paths.insert(
        "/api/v1/openapi.json".to_string(),
        PathItem::new(HttpMethod::Get, operation),
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample_document() -> OpenApi {
        let mut document = base_document("/base");
        add_document_path(&mut document);
        document
    }

    #[test]
    fn document_serializes_and_has_server() {
        let document = sample_document();
        let json = serde_json::to_value(&document).expect("document serializes");
        assert_eq!(json["openapi"], "3.1.0");
        assert_eq!(json["servers"][0]["url"], "/base");
        assert_eq!(json["info"]["title"], "3FS WebUI API");
        assert!(json["paths"]["/api/v1/openapi.json"]["get"].is_object());
    }

    #[test]
    fn root_deployment_omits_server_url() {
        let document = base_document("");
        assert!(document.servers.is_none());
    }

    #[test]
    fn bearer_security_scheme_is_declared() {
        let document = sample_document();
        let components = document.components.expect("components");
        assert!(components.security_schemes.contains_key("bearerAuth"));
        assert!(components.security_schemes.contains_key("ssoCookie"));
        assert!(document.security.is_some());
    }
}
