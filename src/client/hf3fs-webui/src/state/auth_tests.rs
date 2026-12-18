use super::*;
use axum::{extract::State, http::HeaderMap, http::Uri, routing::post, Json, Router};
use std::sync::{Arc, Mutex};

fn data_dir(test: &str) -> PathBuf {
    let unique = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    std::env::temp_dir().join(format!(
        "hf3fs-webui-auth-{test}-{}-{unique}",
        std::process::id()
    ))
}

#[test]
fn secondary_token_is_optional_and_empty_means_primary() {
    for (field, expected) in [
        ("", "primary"),
        ("secondary_auth_token = \"\"", "primary"),
        ("secondary_auth_token = \"secondary\"", "secondary"),
    ] {
        let config: ClusterConfig = toml::from_str(&format!(
            "name = \"test\"\nauth_token = \"primary\"\n{field}\n"
        ))
        .unwrap();
        let cluster = ClusterInfo::from_config(&config);
        assert_eq!(cluster.auth_token, "primary");
        assert_eq!(cluster.node_auth_token(), expected);
        let roundtrip: ClusterConfig = toml::from_str(&toml::to_string(&config).unwrap()).unwrap();
        assert_eq!(roundtrip.secondary_auth_token, config.secondary_auth_token);
    }
}

#[tokio::test]
async fn cluster_edits_preserve_replace_and_clear_secondary_token() {
    let data_dir = data_dir("crud");
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    app.add_cluster("test", "", "", "", "primary", "secondary", "meta")
        .await
        .unwrap();
    assert_eq!(
        app.get_cluster_by_name("test")
            .await
            .unwrap()
            .secondary_auth_token,
        "secondary"
    );

    for (replacement, expected) in [
        (None, "secondary"),
        (Some("updated"), "updated"),
        (Some(""), ""),
    ] {
        app.update_cluster("test", "test", "", "", "", "primary", replacement, "")
            .await
            .unwrap();
        let cluster = app.get_cluster_by_name("test").await.unwrap();
        assert_eq!(cluster.secondary_auth_token, expected);
        assert_eq!(cluster.auth_token, "primary");
        assert_eq!(cluster.meta_token, "meta");
        assert_eq!(
            cluster.node_auth_token(),
            if expected.is_empty() {
                "primary"
            } else {
                expected
            }
        );
    }
    let saved = tokio::fs::read_to_string(data_dir.join("config.toml"))
        .await
        .unwrap();
    assert!(!saved.contains("secondary_auth_token"));
    drop(app);
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    assert_eq!(
        app.get_cluster_by_name("test")
            .await
            .unwrap()
            .node_auth_token(),
        "primary"
    );
    drop(app);
    std::fs::remove_dir_all(data_dir).unwrap();
}

#[derive(Clone)]
struct MockRpc {
    endpoint: String,
    requests: Arc<Mutex<BTreeMap<String, Option<String>>>>,
}

async fn mock_rpc(
    State(mock): State<MockRpc>,
    uri: Uri,
    headers: HeaderMap,
) -> Json<serde_json::Value> {
    mock.requests.lock().unwrap().insert(
        uri.path().to_string(),
        headers
            .get("authorization")
            .map(|value| value.to_str().unwrap().to_string()),
    );
    let value = match uri.path() {
        "/Mgmtd/getRoutingInfo" => serde_json::json!({
            "info": {
                "nodes": {
                    "1": {
                        "type": "STORAGE",
                        "status": "HEARTBEAT_CONNECTED",
                        "app": {"serviceGroups": [{"services": ["StorageSerde"], "endpoints": [mock.endpoint]}]}
                    },
                    "2": {
                        "type": "GC_WORKER",
                        "app": {"serviceGroups": [{"services": ["GcWorkerSerde"], "endpoints": [mock.endpoint]}]}
                    }
                }
            }
        }),
        "/Mgmtd/listClientSessions" => serde_json::json!({"sessions": []}),
        "/Mgmtd/getConfig" => serde_json::json!({"info": {"configVersion": 1, "content": ""}}),
        "/StorageSerde/spaceInfo" => serde_json::json!({"spaceInfos": []}),
        "/StorageSerde/chunkEngineUsage" | "/GcWorkerSerde/getDiskStatus" => {
            serde_json::json!({"disks": []})
        }
        path => panic!("unexpected RPC: {path}"),
    };
    Json(serde_json::json!({"value": value}))
}

#[tokio::test]
async fn refresh_sends_primary_to_mgmtd_and_effective_secondary_to_nodes() {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let endpoint = format!("http://{}", listener.local_addr().unwrap());
    let requests = Arc::new(Mutex::new(BTreeMap::new()));
    let router = Router::new()
        .route("/{service}/{method}", post(mock_rpc))
        .with_state(MockRpc {
            endpoint: endpoint.clone(),
            requests: requests.clone(),
        });
    let server = tokio::spawn(async move { axum::serve(listener, router).await.unwrap() });
    let data_dir = data_dir("requests");
    let app = AppState::new(data_dir.to_str().unwrap()).await;

    for (primary, secondary) in [
        ("primary", "secondary"),
        ("primary", ""),
        ("", "secondary"),
        ("", ""),
    ] {
        app.add_cluster("test", &endpoint, "", "", primary, secondary, "")
            .await
            .unwrap();
        let cluster = app.get_cluster_by_name("test").await.unwrap();
        app.refresh_cluster(&cluster).await;

        let actual = std::mem::take(&mut *requests.lock().unwrap());
        let node_token = if secondary.is_empty() {
            primary
        } else {
            secondary
        };
        let expected = [
            ("/Mgmtd/getRoutingInfo", primary),
            ("/Mgmtd/listClientSessions", primary),
            ("/Mgmtd/getConfig", primary),
            ("/StorageSerde/spaceInfo", node_token),
            ("/StorageSerde/chunkEngineUsage", node_token),
            ("/GcWorkerSerde/getDiskStatus", node_token),
        ]
        .into_iter()
        .map(|(path, token)| {
            (
                path.to_string(),
                (!token.is_empty()).then(|| format!("Bearer {token}")),
            )
        })
        .collect::<BTreeMap<_, _>>();
        assert_eq!(actual, expected);
        {
            let caches = app.caches.read().await;
            let cache = &caches["test"];
            assert!(cache.last_error.is_none());
            assert!(cache.space_info[&1].last_error.is_none());
            assert!(cache.chunk_engine_usage[&1].last_error.is_none());
            assert!(cache.gc_disk_status[&2].last_error.is_none());
        }
        app.delete_cluster("test").await.unwrap();
    }
    server.abort();
    drop(app);
    std::fs::remove_dir_all(data_dir).unwrap();
}
