use chunk_engine::*;

const OLD: &[u8] = &[0x11; 8192];
const PENDING: &[u8] = &[0x22; 8192];
const NEXT: &[u8] = &[0x33; 8192];

fn config(dir: &tempfile::TempDir, create: bool) -> EngineConfig {
    EngineConfig {
        path: dir.path().into(),
        create,
        prefix_len: 2,
        ..Default::default()
    }
}

fn put(data: &[u8], request_id: u64) -> UpdateReq {
    UpdateReq {
        data: data.as_ptr() as _,
        length: data.len() as _,
        is_put: true,
        without_checksum: true,
        use_normal_fd: true,
        last_client_low: 7,
        last_client_high: 9,
        last_request_id: request_id,
        ..Default::default()
    }
}

/// Persist the writes as one batch and abort it, as a failed forward does.
fn abort(engine: &Engine, reqs: &mut [(&[u8], UpdateReq)]) {
    let chunks: Vec<_> = reqs
        .iter_mut()
        .map(|(id, req)| engine.update_chunk(id, req).unwrap())
        .collect();
    engine
        .persist_chunks(
            &chunks.iter().collect::<Vec<_>>(),
            true,
            &mut Default::default(),
        )
        .unwrap();
}

fn assert_committed(engine: &Engine, id: &[u8], ver: u32, data: &[u8]) {
    let chunk = engine.get(id).unwrap().unwrap();
    assert_eq!(chunk.meta().chunk_ver, ver);
    let mut actual = vec![0; chunk.meta().len as usize];
    chunk.pread(&mut actual, 0, true).unwrap();
    assert_eq!(actual, data);
}

fn commit_pending(engine: &Engine, id: &[u8]) {
    let chunk = engine.reopen_pending_chunk(id).unwrap().unwrap();
    engine
        .commit_chunks(vec![chunk], true, &mut Default::default())
        .unwrap();
}

#[test]
fn next_write_builds_on_the_resolved_version() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    engine.update(b"a:x", &mut put(OLD, 1)).unwrap();
    abort(&engine, &mut [(b"a:x", put(PENDING, 2))]);
    assert_committed(&engine, b"a:x", 1, OLD);
    assert_eq!(engine.pending_request(b"a:x").unwrap().request_id, 2);

    commit_pending(&engine, b"a:x");
    assert_committed(&engine, b"a:x", 2, PENDING);
    assert!(engine.pending_request(b"a:x").is_none());
    assert!(engine.reopen_pending_chunk(b"a:x").unwrap().is_none());

    engine.update(b"a:x", &mut put(NEXT, 3)).unwrap();
    drop(engine);
    let engine = Engine::open(&config(&dir, false)).unwrap();
    assert_committed(&engine, b"a:x", 3, NEXT);
    assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
}

#[test]
fn append_sharing_the_committed_position_can_be_resolved() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    engine.update(b"a:x", &mut put(OLD, 1)).unwrap();
    let mut append = put(PENDING, 2);
    append.is_put = false;
    append.offset = OLD.len() as _;
    abort(&engine, &mut [(b"a:x", append)]);

    commit_pending(&engine, b"a:x");
    assert_committed(&engine, b"a:x", 2, &[OLD, PENDING].concat());
}

#[test]
fn dropped_handle_leaves_the_write_pending_across_restart() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    engine.update(b"a:x", &mut put(OLD, 1)).unwrap();
    abort(&engine, &mut [(b"a:x", put(PENDING, 2))]);

    let handle = engine.reopen_pending_chunk(b"a:x").unwrap().unwrap();
    // Only one owner at a time.
    assert!(engine.reopen_pending_chunk(b"a:x").is_err());
    assert!(engine.pending_batch(b"a:x").is_empty());
    drop(handle);
    assert_eq!(engine.pending_batch(b"a:x").len(), 1);
    assert_committed(&engine, b"a:x", 1, OLD);
    drop(engine);

    let engine = Engine::open(&config(&dir, false)).unwrap();
    assert_committed(&engine, b"a:x", 1, OLD);
    commit_pending(&engine, b"a:x");
    assert_committed(&engine, b"a:x", 2, PENDING);
}

#[test]
fn batch_contains_only_the_writes_of_one_request() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    abort(
        &engine,
        &mut [(b"a:y", put(PENDING, 2)), (b"a:x", put(PENDING, 2))],
    );
    abort(&engine, &mut [(b"a:other", put(PENDING, 3))]);
    abort(
        &engine,
        &mut [(b"a:none1", put(PENDING, 0)), (b"a:none2", put(PENDING, 0))],
    );
    abort(&engine, &mut [(b"b:x", put(PENDING, 2))]);

    let batch = |id: &[u8]| -> Vec<Bytes> {
        let chunks = engine.pending_batch(id);
        chunks.into_iter().map(|(id, _)| id).collect()
    };
    let ids = |ids: &[&[u8]]| ids.iter().map(|id| Bytes::from(*id)).collect::<Vec<_>>();
    assert_eq!(batch(b"a:x"), ids(&[b"a:x", b"a:y"]));
    assert_eq!(batch(b"a:y"), ids(&[b"a:x", b"a:y"]));
    assert_eq!(batch(b"a:other"), ids(&[b"a:other"]));
    assert_eq!(batch(b"a:none1"), ids(&[b"a:none1"]));
    assert!(batch(b"a:missing").is_empty());
    assert!(batch(b"a").is_empty());
}

#[test]
fn pending_remove_can_be_resolved() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    engine.update(b"a:x", &mut put(OLD, 1)).unwrap();
    let mut remove = put(&[], 2);
    remove.is_remove = true;
    abort(&engine, &mut [(b"a:x", remove)]);
    assert_committed(&engine, b"a:x", 1, OLD);

    commit_pending(&engine, b"a:x");
    assert!(engine.get(b"a:x").unwrap().is_none());
    engine.update(b"a:x", &mut put(NEXT, 3)).unwrap();
    assert_committed(&engine, b"a:x", 1, NEXT);
}
