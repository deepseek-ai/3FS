use super::*;

fn data_dir(test: &str) -> PathBuf {
    let unique = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    std::env::temp_dir().join(format!(
        "hf3fs-webui-chain-history-{test}-{}-{unique}",
        std::process::id()
    ))
}

async fn cleanup_index_columns(app: &AppState) -> Vec<String> {
    app.db
        .call(|conn| {
            let mut stmt = conn
                .prepare("SELECT name FROM pragma_index_info('idx_chain_history_recorded_at')")
                .map_err(tokio_rusqlite::Error::Rusqlite)?;
            let rows = stmt
                .query_map([], |row| row.get::<_, String>(0))
                .map_err(tokio_rusqlite::Error::Rusqlite)?;
            rows.collect::<Result<Vec<_>, _>>()
                .map_err(tokio_rusqlite::Error::Rusqlite)
        })
        .await
        .unwrap()
}

#[tokio::test]
async fn cleanup_respects_cutoff_across_clusters_and_preserves_cached_versions() {
    let data_dir = data_dir("cutoff");
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    for name in ["alpha", "beta"] {
        app.add_cluster(name, "", "", "", "", "", "").await.unwrap();
    }
    let cutoff = "2026-09-07 12:00:00";
    app.record_chain_history_batch(vec![
        ("alpha".into(), 7, 1, vec![], "2026-09-07 11:59:59".into()),
        ("alpha".into(), 7, 2, vec![], cutoff.into()),
        ("alpha".into(), 7, 3, vec![], "2026-09-07 12:00:01".into()),
        ("beta".into(), 7, 4, vec![], "2026-08-01 00:00:00".into()),
    ])
    .await;

    // Load real persisted baselines, including a chain with only expired history.
    drop(app);
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    {
        let caches = app.caches.read().await;
        assert_eq!(caches["alpha"].chain_versions.get(&7), Some(&3));
        assert_eq!(caches["beta"].chain_versions.get(&7), Some(&4));
    }

    assert_eq!(
        app.cleanup_chain_history_before(cutoff.into())
            .await
            .unwrap(),
        2
    );
    let history = app.get_chain_history("alpha", 7, 10, 0).await;
    assert_eq!(
        history
            .iter()
            .map(|entry| (entry.chain_version, entry.recorded_at.as_str()))
            .collect::<Vec<_>>(),
        vec![(3, "2026-09-07 12:00:01"), (2, cutoff)]
    );
    assert_eq!(app.count_chain_history("beta", 7).await, 0);
    // Cleanup must not make an unchanged chain look newly discovered at runtime.
    {
        let caches = app.caches.read().await;
        assert_eq!(caches["alpha"].chain_versions.get(&7), Some(&3));
        assert_eq!(caches["beta"].chain_versions.get(&7), Some(&4));
    }

    drop(app);
    std::fs::remove_dir_all(data_dir).unwrap();
}

#[tokio::test]
async fn cleanup_drains_multiple_batches_and_is_idempotent() {
    let data_dir = data_dir("batches");
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    let expired_count = CHAIN_HISTORY_CLEANUP_BATCH_SIZE * 2 + 17;
    let mut records = (0..expired_count)
        .map(|version| {
            (
                "alpha".into(),
                7,
                version as u32,
                vec![],
                "2026-09-01 00:00:00".into(),
            )
        })
        .collect::<Vec<_>>();
    records.push((
        "alpha".into(),
        7,
        expired_count as u32,
        vec![],
        "2026-09-08 00:00:00".into(),
    ));
    app.record_chain_history_batch(records).await;
    assert_eq!(app.count_chain_history("alpha", 7).await, expired_count + 1);

    let cutoff = "2026-09-07 00:00:00";
    assert_eq!(
        app.cleanup_chain_history_before(cutoff.into())
            .await
            .unwrap(),
        expired_count
    );
    assert_eq!(app.count_chain_history("alpha", 7).await, 1);
    let history = app.get_chain_history("alpha", 7, 10, 0).await;
    assert_eq!(history[0].chain_version, expired_count as u32);
    assert_eq!(
        app.cleanup_chain_history_before(cutoff.into())
            .await
            .unwrap(),
        0
    );

    drop(app);
    std::fs::remove_dir_all(data_dir).unwrap();
}

#[tokio::test]
async fn startup_adds_cleanup_index_to_fresh_and_existing_databases() {
    let data_dir = data_dir("index");
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    assert_eq!(cleanup_index_columns(&app).await, vec!["recorded_at"]);
    app.record_chain_history_batch(vec![(
        "alpha".into(),
        7,
        1,
        vec![],
        "2026-09-01 00:00:00".into(),
    )])
    .await;

    // Simulate a current-schema database created before retention was introduced.
    app.db
        .call(|conn| {
            conn.execute_batch("DROP INDEX idx_chain_history_recorded_at")
                .map_err(tokio_rusqlite::Error::Rusqlite)
        })
        .await
        .unwrap();
    drop(app);

    let app = AppState::new(data_dir.to_str().unwrap()).await;
    assert_eq!(cleanup_index_columns(&app).await, vec!["recorded_at"]);
    assert_eq!(app.count_chain_history("alpha", 7).await, 1);
    drop(app);

    // Reopening a database that already has the index must also be harmless.
    let app = AppState::new(data_dir.to_str().unwrap()).await;
    assert_eq!(cleanup_index_columns(&app).await, vec!["recorded_at"]);
    assert_eq!(app.count_chain_history("alpha", 7).await, 1);
    drop(app);
    std::fs::remove_dir_all(data_dir).unwrap();
}
