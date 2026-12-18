mod common;

use chunk_engine::*;
use std::collections::BTreeMap;

fn config(dir: &tempfile::TempDir, create: bool) -> EngineConfig {
    EngineConfig {
        path: dir.path().into(),
        create,
        prefix_len: 2,
        ..Default::default()
    }
}

fn put_request(data: &[u8], inline_chunk: bool) -> UpdateReq {
    UpdateReq {
        data: data.as_ptr() as _,
        length: data.len() as _,
        checksum: crc32c::crc32c(data),
        inline_chunk,
        is_put: true,
        use_normal_fd: true,
        ..Default::default()
    }
}

fn assert_content(chunk: &Chunk, expected: &[u8]) {
    assert_eq!(chunk.meta().len as usize, expected.len());
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    if chunk.is_inline() {
        assert_eq!(chunk.meta().inline_data.as_deref(), Some(expected));
    } else {
        let mut actual = vec![0; expected.len()];
        chunk.pread(&mut actual, 0, true).unwrap();
        assert_eq!(actual, expected);
    }
}

#[test]
fn ordered_ids_survive_access_updates_relocation_and_reopen() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let ids: &[&[u8]] = &[
        b"\xee\xff\x80",
        b"\xee\xff\x80a",
        b"\xee\xff\x80a\0",
        b"\xee\xff\x81a",
        b"\xee\xff\xff\0",
    ];
    let original = vec![0x33; 2048];
    let replacement = vec![0x44; 9001];
    for (index, id) in ids.iter().enumerate() {
        engine
            .update(id, &mut put_request(&original, index != 1))
            .unwrap();
        assert_content(&engine.get(id).unwrap().unwrap(), &original);
    }
    engine
        .update(ids[1], &mut put_request(&replacement, false))
        .unwrap();
    let relocated = engine.move_chunk(ids[1], None).unwrap().unwrap();
    assert_content(&relocated, &replacement);
    drop(relocated);

    let mut reads: BTreeMap<_, _> = ids
        .iter()
        .map(|id| {
            (
                *id,
                (
                    GetOption {
                        update_primary_ts: true,
                        update_secondary_ts: true,
                    },
                    None,
                ),
            )
        })
        .collect();
    engine.batch_get(&mut reads, false).unwrap();
    for (_, value) in reads.values() {
        let meta = value.as_ref().unwrap().meta();
        assert_eq!(meta.access_count, 1);
        assert_ne!(meta.access_timestamp.primary_ts(), 0);
    }
    drop(reads);
    // Drain asynchronous access writes before checking the persistent query view.
    engine.stop_and_join();
    let queried = engine
        .query_chunks(b"\xee\xff\x80", b"\xee\xff\xff\x01", 100)
        .unwrap();
    assert_eq!(
        queried
            .iter()
            .map(|(id, _)| id.as_slice())
            .collect::<Vec<_>>(),
        ids
    );
    assert!(queried.iter().all(|(_, meta)| meta.access_count == 1));
    drop(engine);

    let engine = Engine::open(&config(&dir, false)).unwrap();
    assert_eq!(
        engine.meta_store.get_version().unwrap(),
        MetaStore::LATEST_VERSION
    );
    for (index, id) in ids.iter().enumerate() {
        let chunk = engine.get(id).unwrap().unwrap();
        assert_content(&chunk, if index == 1 { &replacement } else { &original });
        assert_eq!(chunk.meta().access_count, 1);
    }
    engine.remove(ids[1]).unwrap();
    assert!(engine.get(ids[1]).unwrap().is_none());
    let stored_access = engine.meta_store.get_access_timestamp(ids[1]).unwrap();
    assert_eq!(stored_access, (AccessTimestamp::default(), 0));
    assert_eq!(
        engine.query_all_chunks(b"\xee\xff").unwrap().len(),
        ids.len() - 1
    );
}

#[test]
fn ordered_prefix_delete_stops_at_the_prefix_boundary() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let deleted: &[&[u8]] = &[b"p:\x80a", b"p:\x80a\0", b"p:\x80a\xff"];
    let retained: &[&[u8]] = &[b"p:a", b"p:\x80b", b"p:\x81a", b"q:\x80a"];
    for id in deleted.iter().chain(retained) {
        engine
            .update(id, &mut put_request(b"payload", true))
            .unwrap();
    }
    assert_eq!(engine.batch_remove(b"p:\x80a", 2).unwrap(), 2);
    assert!(engine.get(deleted[0]).unwrap().is_none());
    assert!(engine.get(deleted[1]).unwrap().is_none());
    assert!(engine.get(deleted[2]).unwrap().is_some());
    assert_eq!(engine.batch_remove(b"p:\x80a", u64::MAX).unwrap(), 1);
    assert_eq!(engine.batch_remove(b"p:\x80a", u64::MAX).unwrap(), 0);
    for id in retained {
        assert_content(&engine.get(id).unwrap().unwrap(), b"payload");
    }
    let prefix_ids: Vec<_> = engine
        .query_all_chunks(b"p:")
        .unwrap()
        .into_iter()
        .map(|(id, _)| id)
        .collect();
    assert_eq!(prefix_ids.len(), 3);
    assert!(prefix_ids.iter().all(|id| id.starts_with(b"p:")));
}

#[test]
fn prefix_delete_respects_total_limit_across_batches() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    for i in 0..4098u16 {
        let id = [b"p:\x80".as_slice(), &i.to_be_bytes()].concat();
        engine
            .update(&id, &mut put_request(b"payload", true))
            .unwrap();
    }
    let non_matching_id = b"q:\x80\0\0";
    engine
        .update(non_matching_id, &mut put_request(b"payload", true))
        .unwrap();

    assert_eq!(engine.batch_remove(b"p:", 4097).unwrap(), 4097);
    assert_eq!(engine.query_all_chunks(b"p:").unwrap().len(), 1);
    assert_eq!(engine.batch_remove(b"p:", u64::MAX).unwrap(), 1);
    assert!(engine.query_all_chunks(b"p:").unwrap().is_empty());
    assert_content(&engine.get(non_matching_id).unwrap().unwrap(), b"payload");
}

#[test]
fn ordered_range_pagination_crosses_markers_without_transforming_ids() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let ids: &[&[u8]] = &[
        b"p:\x80",
        b"p:\x80\0",
        b"p:\x80a",
        b"p:\x80a\0",
        b"p:\x80\xff",
        b"p:\x81",
        b"p:\x81\0",
        b"p:\xff",
        b"p:\xff\0",
    ];
    for id in ids {
        engine
            .update(id, &mut put_request(b"payload", true))
            .unwrap();
    }
    let mut begin = b"p:\x80".to_vec();
    let mut visited = Vec::new();
    loop {
        let page = engine.query_chunks(&begin, b"p:\xff\x01", 2).unwrap();
        let Some((last, _)) = page.last() else { break };
        begin = last.to_vec();
        begin.push(0);
        visited.extend(page.into_iter().map(|(id, _)| id));
    }
    assert_eq!(
        visited.iter().map(|id| id.as_slice()).collect::<Vec<_>>(),
        ids
    );
}

#[test]
fn ordered_ids_recover_uncommitted_original_ids() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let existing = b"p:\x81existing";
    let created = b"p:\xffnew\0";
    let original = vec![0x11; 8192];
    let replacement = vec![0x22; 9001];
    engine
        .update(existing, &mut put_request(&original, false))
        .unwrap();
    let pending_update = engine
        .update_chunk(existing, &mut put_request(&replacement, false))
        .unwrap();
    let pending_create = engine
        .update_chunk(created, &mut put_request(b"pending", true))
        .unwrap();
    engine
        .persist_chunks(
            &[&pending_update, &pending_create],
            true,
            &mut Default::default(),
        )
        .unwrap();
    drop(pending_update);
    drop(pending_create);
    drop(engine);

    let engine = Engine::open(&config(&dir, false)).unwrap();
    assert_content(&engine.get(existing).unwrap().unwrap(), &original);
    assert!(engine.get(created).unwrap().is_none());
    let mut recovered: Vec<_> = engine
        .query_uncommitted_chunks(b"p:")
        .unwrap()
        .into_iter()
        .map(|(id, _)| id)
        .collect();
    recovered.sort();
    assert_eq!(
        recovered.iter().map(|id| id.as_slice()).collect::<Vec<_>>(),
        [existing.as_slice(), created.as_slice()]
    );
    engine.handle_uncommitted_chunks(b"p:", 9).unwrap();
    assert_content(&engine.get(existing).unwrap().unwrap(), &replacement);
    assert_content(&engine.get(created).unwrap().unwrap(), b"pending");
    assert!(engine.query_uncommitted_chunks(b"p:").unwrap().is_empty());
    let by_timestamp = engine
        .query_chunks_by_timestamp(b"p:", 0, u64::MAX, None, 10)
        .unwrap();
    // Timestamp indexing still excludes inline chunks, independently of ID encoding.
    assert_eq!(by_timestamp.len(), 1);
    assert_eq!(by_timestamp[0].0.as_slice(), existing);
    drop(engine);

    let engine = Engine::open(&config(&dir, false)).unwrap();
    assert_content(&engine.get(existing).unwrap().unwrap(), &replacement);
    assert_content(&engine.get(created).unwrap().unwrap(), b"pending");
}
