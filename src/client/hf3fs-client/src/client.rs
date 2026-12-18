use serde::de::DeserializeOwned;
use serde::Serialize;
use std::sync::atomic::{AtomicUsize, Ordering};

use crate::types::*;

/// Default HTTP auth token matching the server-side default in Processor::Config.
pub const DEFAULT_HTTP_AUTH_TOKEN: &str = "hf3fs-default-http-token";

// ---------------------------------------------------------------------------
// Error type
// ---------------------------------------------------------------------------

#[derive(Debug, thiserror::Error)]
pub enum ClientError {
    #[error("HTTP error: {0}")]
    Http(#[from] reqwest::Error),

    #[error("RPC error (code={code}): {error_type} - {msg}")]
    Rpc {
        code: u16,
        error_type: String,
        msg: String,
    },

    #[error("JSON error: {0}")]
    Json(#[from] serde_json::Error),

    #[error("all endpoints failed, last error: {0}")]
    AllEndpointsFailed(Box<ClientError>),
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

/// Async HTTP client for the 3FS management daemon (mgmtd).
///
/// The client holds a list of mgmtd endpoints and a cluster ID.  Each RPC
/// call starts from the last known good endpoint to minimise latency when
/// the primary mgmtd node doesn't change between calls.
pub struct MgmtdClient {
    http: reqwest::Client,
    endpoints: Vec<String>,
    cluster_id: String,
    auth_token: Option<String>,
    /// Index of the last endpoint that returned a successful (non-error) RPC
    /// response.  The next call starts from this index, avoiding unnecessary
    /// round-trips to non-primary nodes.
    last_good: AtomicUsize,
}

impl MgmtdClient {
    /// Create a new client.
    ///
    /// `endpoints` should look like `["http://127.0.0.1:8020"]`.
    /// `cluster_id` is the 3FS cluster identifier (e.g. `"test-cluster"`).
    pub fn new(endpoints: Vec<String>, cluster_id: String) -> Self {
        let http = reqwest::Client::builder()
            .no_proxy()
            .build()
            .expect("failed to build reqwest client");

        Self {
            http,
            endpoints,
            cluster_id,
            auth_token: Some(DEFAULT_HTTP_AUTH_TOKEN.to_string()),
            last_good: AtomicUsize::new(0),
        }
    }

    /// Create a new client with an authentication token.
    ///
    /// When set, every HTTP request will include an
    /// `Authorization: Bearer <token>` header.
    pub fn with_auth(mut self, token: String) -> Self {
        if token.is_empty() {
            self.auth_token = None;
        } else {
            self.auth_token = Some(token);
        }
        self
    }

    // -- generic RPC call ---------------------------------------------------

    /// Perform a JSON-over-HTTP RPC call.
    ///
    /// The endpoint format is `POST http://<host>:<port>/<service>/<method>`.
    /// The request body is the JSON-serialized `req`.  The response is parsed
    /// as an [`RpcResult<Rsp>`]; if the result is an error, a
    /// [`ClientError::Rpc`] is returned.
    ///
    /// Tries endpoints starting from the last successful one, wrapping around
    /// to cover all endpoints exactly once before giving up.
    async fn call<Req: Serialize, Rsp: DeserializeOwned>(
        &self,
        service: &str,
        method: &str,
        req: &Req,
    ) -> Result<Rsp, ClientError> {
        let n = self.endpoints.len();
        if n == 0 {
            return Err(ClientError::AllEndpointsFailed(Box::new(
                ClientError::Rpc {
                    code: 0,
                    error_type: "NO_ENDPOINTS".to_string(),
                    msg: "no endpoints configured".to_string(),
                },
            )));
        }

        let start = self.last_good.load(Ordering::Relaxed) % n;
        let mut last_err: Option<ClientError> = None;

        for offset in 0..n {
            let idx = (start + offset) % n;
            let endpoint = &self.endpoints[idx];
            let url = format!("{}/{}/{}", endpoint.trim_end_matches('/'), service, method);

            match self.do_call::<Req, Rsp>(&url, req).await {
                Ok(rsp) => {
                    self.last_good.store(idx, Ordering::Relaxed);
                    return Ok(rsp);
                }
                Err(e) => {
                    last_err = Some(e);
                }
            }
        }

        Err(ClientError::AllEndpointsFailed(Box::new(last_err.unwrap())))
    }

    async fn do_call<Req: Serialize, Rsp: DeserializeOwned>(
        &self,
        url: &str,
        req: &Req,
    ) -> Result<Rsp, ClientError> {
        let mut builder = self.http.post(url).json(req);
        if let Some(token) = &self.auth_token {
            builder = builder.header("Authorization", format!("Bearer {token}"));
        }
        let response = builder.send().await?;
        let body = response.text().await?;
        let result: RpcResult<Rsp> = serde_json::from_str(&body)?;

        match result {
            RpcResult::Value(data) => Ok(data),
            RpcResult::Error(err) => Err(ClientError::Rpc {
                code: err.code,
                error_type: err.error_type,
                msg: err.msg,
            }),
        }
    }

    // -- public API ---------------------------------------------------------

    /// Fetch the full routing info snapshot.  Pass `version = 0` to get the
    /// latest version unconditionally.
    pub async fn get_routing_info(&self, version: u64) -> Result<GetRoutingInfoRsp, ClientError> {
        self.call(
            "Mgmtd",
            "getRoutingInfo",
            &GetRoutingInfoReq {
                cluster_id: self.cluster_id.clone(),
                routing_info_version: version,
            },
        )
        .await
    }

    /// Fetch the configuration for the given node type.
    /// When `version > 0`, fetches that exact version; when `version == 0`,
    /// fetches the latest version.
    pub async fn get_config(
        &self,
        node_type: NodeType,
        version: u64,
    ) -> Result<GetConfigRsp, ClientError> {
        self.call(
            "Mgmtd",
            "getConfig",
            &GetConfigReq {
                cluster_id: self.cluster_id.clone(),
                node_type,
                config_version: version,
                exact_version: version > 0,
            },
        )
        .await
    }

    /// List all active client sessions.
    pub async fn list_client_sessions(&self) -> Result<ListClientSessionsRsp, ClientError> {
        self.call(
            "Mgmtd",
            "listClientSessions",
            &ListClientSessionsReq {
                cluster_id: self.cluster_id.clone(),
            },
        )
        .await
    }

    /// Push a new configuration for the given node type.
    pub async fn set_config(
        &self,
        node_type: NodeType,
        content: String,
        desc: String,
    ) -> Result<SetConfigRsp, ClientError> {
        self.call(
            "Mgmtd",
            "setConfig",
            &SetConfigReq {
                cluster_id: self.cluster_id.clone(),
                node_type,
                content,
                desc,
            },
        )
        .await
    }

    /// Enable a previously disabled storage target.
    pub async fn enable_target(&self, target_id: u64) -> Result<EnableTargetRsp, ClientError> {
        self.call(
            "Mgmtd",
            "enableTarget",
            &EnableTargetReq {
                cluster_id: self.cluster_id.clone(),
                target_id,
            },
        )
        .await
    }

    /// Disable a storage target.
    pub async fn disable_target(&self, target_id: u64) -> Result<DisableTargetRsp, ClientError> {
        self.call(
            "Mgmtd",
            "disableTarget",
            &DisableTargetReq {
                cluster_id: self.cluster_id.clone(),
                target_id,
            },
        )
        .await
    }

    /// Get config versions for all node types.
    pub async fn get_config_versions(&self) -> Result<GetConfigVersionsRsp, ClientError> {
        self.call(
            "Mgmtd",
            "getConfigVersions",
            &GetConfigVersionsReq {
                cluster_id: self.cluster_id.clone(),
            },
        )
        .await
    }

    /// List orphan targets (targets not associated with any chain).
    pub async fn list_orphan_targets(&self) -> Result<ListOrphanTargetsRsp, ClientError> {
        self.call(
            "Mgmtd",
            "listOrphanTargets",
            &ListOrphanTargetsReq {
                cluster_id: self.cluster_id.clone(),
            },
        )
        .await
    }
}
