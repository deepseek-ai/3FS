use serde::de::DeserializeOwned;
use serde::Serialize;

use crate::client::ClientError;
use crate::types::*;

/// Async client for calling RPCs on a specific node endpoint (e.g. storage node, GC worker).
pub struct NodeClient {
    http: reqwest::Client,
    endpoint: String,
    auth_token: Option<String>,
}

impl NodeClient {
    /// Create a client with a **new** `reqwest::Client` (own connection pool).
    ///
    /// Prefer `with_shared_http` when making many concurrent requests to
    /// different endpoints — sharing a single `reqwest::Client` across all
    /// `NodeClient` instances avoids creating hundreds of connection pools and
    /// prevents the memory growth caused by keep-alive connections accumulating.
    pub fn new(endpoint: String) -> Self {
        let http = reqwest::Client::builder()
            .no_proxy()
            .timeout(std::time::Duration::from_secs(5))
            .build()
            .expect("failed to build reqwest client");
        Self {
            http,
            endpoint,
            auth_token: Some(crate::client::DEFAULT_HTTP_AUTH_TOKEN.to_string()),
        }
    }

    /// Create a client that reuses an existing `reqwest::Client`.
    ///
    /// `reqwest::Client` is internally `Arc`-wrapped, so cloning it is cheap.
    /// Use this when creating many short-lived `NodeClient` instances to fan
    /// out requests across many endpoints (e.g. polling all storage nodes).
    pub fn with_shared_http(http: reqwest::Client, endpoint: String) -> Self {
        Self {
            http,
            endpoint,
            auth_token: Some(crate::client::DEFAULT_HTTP_AUTH_TOKEN.to_string()),
        }
    }

    /// Set an authentication token. Every HTTP request will include
    /// an `Authorization: Bearer <token>` header.
    pub fn with_auth(mut self, token: String) -> Self {
        if token.is_empty() {
            self.auth_token = None;
        } else {
            self.auth_token = Some(token);
        }
        self
    }

    async fn call<Req: Serialize, Rsp: DeserializeOwned>(
        &self,
        service: &str,
        method: &str,
        req: &Req,
    ) -> Result<Rsp, ClientError> {
        let url = format!(
            "{}/{}/{}",
            self.endpoint.trim_end_matches('/'),
            service,
            method
        );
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

    // Storage service methods

    /// Query disk space information from a storage node.
    pub async fn space_info(&self) -> Result<SpaceInfoRsp, ClientError> {
        self.call("StorageSerde", "spaceInfo", &SpaceInfoReq::default())
            .await
    }

    /// Query all targets on a storage node.
    pub async fn query_targets(&self) -> Result<QueryTargetsRsp, ClientError> {
        self.call("StorageSerde", "queryTargets", &QueryTargetsReq::default())
            .await
    }

    // GC Worker methods

    /// Get per-disk GC observability snapshot (with enriched per-chain status) from a GC worker.
    /// Pass an empty `node_ids` vec to query all nodes.
    pub async fn get_disk_status(
        &self,
        node_ids: Vec<u32>,
    ) -> Result<GetDiskStatusRsp, ClientError> {
        self.call(
            "GcWorkerSerde",
            "getDiskStatus",
            &GetDiskStatusReq { node_ids },
        )
        .await
    }

    /// Query chunk metadata from a single storage target.
    /// The chunk_id should be in the readable form "XXXXXXXX-XXXXXXXX-XXXXXXXX-XXXXXXXX".
    pub async fn query_chunk(
        &self,
        chain_id: u32,
        chunk_id: &str,
    ) -> Result<QueryChunkRsp, ClientError> {
        self.call(
            "StorageSerde",
            "queryChunk",
            &QueryChunkReq {
                chain_id,
                chunk_id: chunk_id.to_string(),
            },
        )
        .await
    }

    /// Query inode metadata by inode ID via the MetaSerde service.
    /// `meta_token` is the meta-service auth token (separate from the storage token).
    /// InodeId is serialised as a string in the readable JSON format.
    pub async fn batch_stat(
        &self,
        inode_ids: Vec<u64>,
        meta_token: &str,
    ) -> Result<BatchStatRsp, ClientError> {
        let inode_id_strs: Vec<String> = inode_ids.iter().map(|id| id.to_string()).collect();
        let req = serde_json::json!({
            "user": { "uid": 0, "gid": 0, "groups": [], "token": meta_token },
            "client": { "uuid": "00000000-0000-0000-0000-000000000000" },
            "forward": 0,
            "uuid": "00000000-0000-0000-0000-000000000000",
            "clientFeatures": crate::layout::PROGRESSIVE_STRIPE_LAYOUT,
            "inodeIds": inode_id_strs
        });
        self.call("MetaSerde", "batchStat", &req).await
    }

    /// Query inode metadata by file path via the MetaSerde `stat` RPC.
    /// Returns the raw StatRsp JSON (wrapped in RpcResult envelope).
    pub async fn stat_by_path(
        &self,
        path: &str,
        meta_token: &str,
    ) -> Result<serde_json::Value, ClientError> {
        let req = serde_json::json!({
            "user": { "uid": 0, "gid": 0, "groups": [], "token": meta_token },
            "client": { "uuid": "00000000-0000-0000-0000-000000000000" },
            "forward": 0,
            "uuid": "00000000-0000-0000-0000-000000000000",
            "clientFeatures": crate::layout::PROGRESSIVE_STRIPE_LAYOUT,
            "path": { "path": path },
            "flags": "0"
        });
        self.call("MetaSerde", "stat", &req).await
    }

    /// Query per-disk, per-chunk-size chunk engine usage statistics (method #21).
    pub async fn chunk_engine_usage(&self) -> Result<ChunkEngineUsageRsp, ClientError> {
        self.call("StorageSerde", "chunkEngineUsage", &serde_json::json!({}))
            .await
    }

    /// Check chunk integrity on a single storage target without transferring data.
    ///
    /// Uses `batchRead` with `BYPASS_RDMAXMIT (2) | FORCE_VERIFY_CHECKSUM (32)` so
    /// the storage node reads the chunk locally and verifies its CRC32C, returning
    /// only the length and checksum — no data bytes are sent over the network.
    ///
    /// Returns `Ok((length_read, checksum_type, checksum_value))` on success, or an
    /// error string if the storage node reported a read or checksum failure.
    pub async fn check_chunk(
        &self,
        chain_id: u32,
        chain_ver: u32,
        chunk_id: &str,
        length: u32,
    ) -> Result<(u32, String, u32), ClientError> {
        const BYPASS_RDMAXMIT: u32 = 2;
        const FORCE_VERIFY_CHECKSUM: u32 = 32;
        let req = serde_json::json!({
            "payloads": [{
                "offset": 0,
                "length": length,
                "key": {
                    "vChainId": {"chainId": chain_id, "chainVer": chain_ver},
                    "chunkId": chunk_id
                }
            }],
            "featureFlags": BYPASS_RDMAXMIT | FORCE_VERIFY_CHECKSUM,
            "checksumType": "CRC32C"
        });
        let rsp: serde_json::Value = self.call("StorageSerde", "batchRead", &req).await?;
        let result = rsp
            .get("results")
            .and_then(|r| r.as_array())
            .and_then(|a| a.first())
            .ok_or_else(|| ClientError::Rpc {
                code: 0,
                error_type: "Internal".into(),
                msg: "batchRead: empty results".into(),
            })?;

        // lengthInfo is Result<u32>: {"value": N} on success or {"error": {...}} on failure.
        if let Some(err) = result.get("lengthInfo").and_then(|l| l.get("error")) {
            return Err(ClientError::Rpc {
                code: err.get("code").and_then(|v| v.as_u64()).unwrap_or(0) as u16,
                error_type: err
                    .get("type")
                    .and_then(|v| v.as_str())
                    .unwrap_or("Unknown")
                    .into(),
                msg: err
                    .get("msg")
                    .and_then(|v| v.as_str())
                    .unwrap_or("unknown error")
                    .into(),
            });
        }
        let len = result
            .get("lengthInfo")
            .and_then(|l| l.get("value"))
            .and_then(|v| v.as_u64())
            .unwrap_or(0) as u32;
        let checksum_type = result
            .get("checksum")
            .and_then(|c| c.get("type"))
            .and_then(|v| v.as_str())
            .unwrap_or("NONE")
            .to_string();
        let checksum_value = result
            .get("checksum")
            .and_then(|c| c.get("value"))
            .and_then(|v| v.as_u64())
            .unwrap_or(0) as u32;
        Ok((len, checksum_type, checksum_value))
    }

    // Core service methods (available on all daemons)

    /// Ping a service endpoint with an echo request.
    pub async fn echo(&self, service: &str) -> Result<(), ClientError> {
        let _: serde_json::Value = self
            .call(service, "echo", &serde_json::json!({"str": "ping"}))
            .await?;
        Ok(())
    }
}

#[cfg(test)]
mod feature_tests {
    use super::NodeClient;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    #[tokio::test]
    async fn meta_requests_advertise_progressive_layout_support() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let client = NodeClient::new(format!("http://{}", listener.local_addr().unwrap()));
        let server = tokio::spawn(async move {
            for method in ["batchStat", "stat"] {
                let (mut socket, _) = listener.accept().await.unwrap();
                let mut data = Vec::new();
                let (header_end, length) = loop {
                    let mut byte = [0];
                    socket.read_exact(&mut byte).await.unwrap();
                    data.push(byte[0]);
                    if data.ends_with(b"\r\n\r\n") {
                        let headers = String::from_utf8_lossy(&data);
                        assert!(headers.starts_with(&format!("POST /MetaSerde/{method} ")));
                        let length = headers
                            .lines()
                            .find_map(|line| {
                                let (key, value) = line.split_once(':')?;
                                key.eq_ignore_ascii_case("content-length")
                                    .then(|| value.trim().parse::<usize>().unwrap())
                            })
                            .unwrap();
                        break (data.len(), length);
                    }
                };
                data.resize(header_end + length, 0);
                socket.read_exact(&mut data[header_end..]).await.unwrap();
                let body: serde_json::Value = serde_json::from_slice(&data[header_end..]).unwrap();
                assert_eq!(
                    body["clientFeatures"],
                    crate::layout::PROGRESSIVE_STRIPE_LAYOUT
                );
                let response = r#"{"value":{"inodes":[]}}"#;
                socket.write_all(format!("HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{response}",response.len()).as_bytes()).await.unwrap();
            }
        });
        client.batch_stat(vec![123], "test").await.unwrap();
        client.stat_by_path("/test", "test").await.unwrap();
        server.await.unwrap();
    }
}
