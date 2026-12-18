mod common;

use chunk_engine::*;
use std::collections::BTreeMap;

fn put_request(data: &[u8], inline_chunk: bool) -> UpdateReq {
    UpdateReq {
        data: data.as_ptr() as _,
        length: data.len() as _,
        inline_chunk,
        is_put: true,
        without_checksum: true,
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

fn pending_reader(engine: &Engine, id: &[u8]) -> ChunkArc {
    let mut chunks = BTreeMap::from([(id, (GetOption::default(), None))]);
    engine.batch_get(&mut chunks, true).unwrap();
    chunks.remove(id).unwrap().1.unwrap()
}

fn occupied_size(engine: &Engine) -> Size {
    let used = engine.used_size();
    used.allocated_size - used.reserved_size
}

fn assert_no_null_position_keys(engine: &Engine) {
    for key in [
        MetaKey::pos_to_chunk_key(Position::null()),
        MetaKey::group_bits_key(Position::null().group_id()),
    ] {
        let mut iterator = engine.meta_store.iterator();
        iterator.seek(&key).unwrap();
        assert_ne!(iterator.key(), Some(key.as_ref()));
    }
}

#[test]
fn test_cross_format_pending_recovery_and_commit() {
    for old_inline in [true, false] {
        for is_syncing in [false, true] {
            let dir = tempfile::tempdir().unwrap();
            let mut config = EngineConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            };
            let id = b"chunk".as_slice();
            let old_data = vec![17; if old_inline { 31 } else { 8193 }];
            let new_data = vec![29; if old_inline { 9001 } else { 47 }];
            let engine = Engine::open(&config).unwrap();
            let mut original_request = put_request(&old_data, old_inline);
            original_request.desired_tag = b"original";
            let old = engine.update(id, &mut original_request).unwrap();
            let old_meta = old.meta().clone();
            let mut request = put_request(&new_data, !old_inline);
            request.expected_tag = b"original";
            request.desired_tag = b"replacement";
            request.is_syncing = is_syncing;
            request.update_ver = old_meta.chunk_ver + 1;
            let pending = engine.update_chunk(id, &mut request).unwrap();
            let pending_meta = pending.meta().clone();
            engine
                .persist_chunks(&[&pending], true, &mut Default::default())
                .unwrap();
            drop(pending);
            drop(old);
            drop(engine);

            config.create = false;
            let engine = Engine::open(&config).unwrap();
            assert_no_null_position_keys(&engine);
            let old_reader = engine.get(id).unwrap().unwrap();
            assert_eq!(old_reader.meta(), &old_meta);
            assert_content(&old_reader, &old_data);
            let new_reader = pending_reader(&engine, id);
            assert_eq!(new_reader.meta(), &pending_meta);
            assert_content(&new_reader, &new_data);
            assert_eq!(engine.query_uncommitted_chunks(&[]).unwrap().len(), 1);

            engine.handle_uncommitted_chunks(&[], 7).unwrap();
            assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
            let committed = engine.get(id).unwrap().unwrap();
            assert_eq!(committed.is_inline(), !old_inline);
            assert_eq!(committed.meta().chunk_ver, pending_meta.chunk_ver);
            assert_eq!(committed.meta().chain_ver, 7);
            assert_eq!(committed.meta().etag, pending_meta.etag);
            assert!(!committed.meta().uncommitted);
            assert_content(&committed, &new_data);
            assert_content(&old_reader, &old_data);
            assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);
            drop(old_reader);
            let final_size = if old_inline {
                CHUNK_SIZE_SMALL
            } else {
                Size::zero()
            };
            assert_eq!(occupied_size(&engine), final_size);
            assert_eq!(
                engine.meta_store.query_used_size(&[]).unwrap(),
                final_size.0
            );
            assert_no_null_position_keys(&engine);
            drop(new_reader);
            drop(committed);
            drop(engine);

            let engine = Engine::open(&config).unwrap();
            assert_content(&engine.get(id).unwrap().unwrap(), &new_data);
            assert_eq!(occupied_size(&engine), final_size);
        }
    }
}

#[test]
fn test_new_inline_pending_recovery_has_no_null_position_keys() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    };
    let engine = Engine::open(&config).unwrap();
    let data = b"new inline";
    let ids = [b"a".as_slice(), b"b".as_slice()];
    let pending = ids.map(|id| {
        engine
            .update_chunk(id, &mut put_request(data, true))
            .unwrap()
    });
    engine
        .persist_chunks(
            &pending.iter().collect::<Vec<_>>(),
            true,
            &mut Default::default(),
        )
        .unwrap();
    drop(pending);
    drop(engine);

    config.create = false;
    let engine = Engine::open(&config).unwrap();
    assert_no_null_position_keys(&engine);
    assert_eq!(
        engine.query_uncommitted_chunks(&[]).unwrap().len(),
        ids.len()
    );
    for id in ids {
        assert!(engine.get(id).unwrap().is_none());
        assert_content(&pending_reader(&engine, id), data);
    }
    engine.handle_uncommitted_chunks(&[], 3).unwrap();
    for id in ids {
        assert_content(&engine.get(id).unwrap().unwrap(), data);
    }
    assert_eq!(occupied_size(&engine), Size::zero());
    assert_no_null_position_keys(&engine);
}

#[test]
fn test_recovered_pending_slot_reclaimed_after_replacement_and_last_reader() {
    for old_exists in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let mut config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let id = b"chunk".as_slice();
        let data = vec![43; 8193];
        let engine = Engine::open(&config).unwrap();
        if old_exists {
            engine.update(id, &mut put_request(b"old", true)).unwrap();
        }
        let pending = engine
            .update_chunk(id, &mut put_request(&data, false))
            .unwrap();
        let pending_pos = pending.meta().pos;
        engine
            .persist_chunks(&[&pending], true, &mut Default::default())
            .unwrap();
        drop(pending);
        drop(engine);

        config.create = false;
        let engine = Engine::open(&config).unwrap();
        let reader = pending_reader(&engine, id);
        assert_eq!(reader.meta().pos, pending_pos);
        engine
            .update(id, &mut put_request(b"replacement", true))
            .unwrap();
        assert_content(&reader, &data);
        assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);

        let probe = engine
            .update_chunk(b"probe", &mut put_request(&data, false))
            .unwrap();
        assert_ne!(probe.meta().pos, pending_pos);
        drop(probe);
        drop(reader);
        assert_eq!(occupied_size(&engine), Size::zero());
        assert_eq!(engine.used_size().position_count, 0);

        let probe = engine
            .update_chunk(b"probe", &mut put_request(&data, false))
            .unwrap();
        assert_eq!(probe.meta().pos, pending_pos);
        assert_content(&probe.chunk, &data);
    }
}

#[test]
fn test_recovered_same_position_write_keeps_committed_slot_alive() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    };
    let id = b"chunk".as_slice();
    let data = vec![61; 4096];
    let engine = Engine::open(&config).unwrap();
    let old = engine.update(id, &mut put_request(&data, false)).unwrap();
    let old_pos = old.meta().pos;
    let mut append = put_request(&data, false);
    append.is_put = false;
    append.offset = data.len() as _;
    let pending = engine.update_chunk(id, &mut append).unwrap();
    assert_eq!(pending.meta().pos, old_pos);
    engine
        .persist_chunks(&[&pending], true, &mut Default::default())
        .unwrap();
    drop(pending);
    drop(old);
    drop(engine);

    config.create = false;
    let engine = Engine::open(&config).unwrap();
    let replacement = engine
        .update_chunk(id, &mut put_request(b"inline", true))
        .unwrap();
    engine
        .persist_chunks(&[&replacement], true, &mut Default::default())
        .unwrap();
    // Remove all in-memory references to the old disk slot. Its committed
    // metadata still owns it even though the recovered append was abandoned.
    engine.meta_cache.entry_by_ref(id).remove();
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);
    let probe = engine
        .update_chunk(b"probe", &mut put_request(&data, false))
        .unwrap();
    assert_ne!(probe.meta().pos, old_pos);
    drop(probe);
    assert_content(&engine.get(id).unwrap().unwrap(), &data);
    engine.commit_chunk(replacement, true).unwrap();
    assert_eq!(occupied_size(&engine), Size::zero());
}
