use super::*;
use axum::{extract::State, http::Uri, routing::post, Json, Router};
use std::sync::{Arc, Mutex};

fn data_dir(test: &str) -> PathBuf {
    let unique = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    std::env::temp_dir().join(format!(
        "hf3fs-webui-refresh-{test}-{}-{unique}",
        std::process::id()
    ))
}

/// Minimal mgmtd stub: one chain with a SERVING replica (1001, used size 1000)
/// and a SYNCING replica (1002) whose `usedSize` the test controls.
#[derive(Clone)]
struct MockRpc {
    syncing_used_size: Arc<Mutex<u64>>,
}

async fn mock_rpc(State(mock): State<MockRpc>, uri: Uri) -> Json<serde_json::Value> {
    let value = match uri.path() {
        "/Mgmtd/getRoutingInfo" => {
            let syncing_used_size = *mock.syncing_used_size.lock().unwrap();
            serde_json::json!({
                "info": {
                    // The version stays constant while only `usedSize` moves,
                    // mirroring mgmtd: used sizes are hot heartbeat data and do
                    // not promote the routing-info version.
                    "routingInfoVersion": 42,
                    "chains": {
                        "100": {
                            "chainId": 100,
                            "chainVersion": 7,
                            "targets": [
                                {"targetId": 1001, "publicState": "SERVING"},
                                {"targetId": 1002, "publicState": "SYNCING"}
                            ]
                        }
                    },
                    "targets": {
                        "1001": {
                            "targetId": 1001,
                            "chainId": 100,
                            "nodeId": 1,
                            "diskIndex": 0,
                            "publicState": "SERVING",
                            "usedSize": 1000
                        },
                        "1002": {
                            "targetId": 1002,
                            "chainId": 100,
                            "nodeId": 2,
                            "diskIndex": 0,
                            "publicState": "SYNCING",
                            "usedSize": syncing_used_size
                        }
                    }
                }
            })
        }
        "/Mgmtd/listClientSessions" => serde_json::json!({"sessions": []}),
        path => panic!("unexpected RPC: {path}"),
    };
    Json(serde_json::json!({"value": value}))
}

async fn sync_progress(app: &AppState) -> (Option<f64>, Option<f64>) {
    let caches = app.caches.read().await;
    let cache = &caches["test"];
    let health = cache.chain_health().expect("health index");
    (
        health.target_sync_progress(1002),
        health.disk_sync_progress(2, 0),
    )
}

#[tokio::test]
async fn syncing_progress_follows_used_size_within_one_routing_info_version() {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let endpoint = format!("http://{}", listener.local_addr().unwrap());
    let syncing_used_size = Arc::new(Mutex::new(250u64));
    let router = Router::new()
        .route("/{service}/{method}", post(mock_rpc))
        .with_state(MockRpc {
            syncing_used_size: syncing_used_size.clone(),
        });
    let server = tokio::spawn(async move { axum::serve(listener, router).await.unwrap() });
    let data_dir = data_dir("sync-progress");
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    app.add_cluster("test", &endpoint, "", "", "", "", "")
        .await
        .unwrap();
    let cluster = app.get_cluster_by_name("test").await.unwrap();

    app.refresh_cluster(&cluster).await;
    assert_eq!(
        sync_progress(&app).await,
        (Some(25.0), Some(25.0)),
        "250 of the 1000-byte reference replica"
    );
    let version_since = {
        let caches = app.caches.read().await;
        caches["test"].version_since.clone()
    };

    // Only the hot used size advances: the routing-info version (and therefore
    // `version_since`) stays put, so this is the case that used to keep the
    // stale index alive.
    *syncing_used_size.lock().unwrap() = 500;
    app.refresh_cluster(&cluster).await;
    {
        let caches = app.caches.read().await;
        let cache = &caches["test"];
        assert_eq!(
            cache.info.as_ref().unwrap().routing_info_version,
            42,
            "the stub keeps the routing-info version constant"
        );
        assert_eq!(cache.version_since, version_since);
    }
    assert_eq!(
        sync_progress(&app).await,
        (Some(50.0), Some(50.0)),
        "the derived index is rebuilt from the new used size even without a version change"
    );

    server.abort();
    drop(app);
    std::fs::remove_dir_all(data_dir).unwrap();
}
