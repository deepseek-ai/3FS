mod common;

use chunk_engine::*;
use std::collections::{BTreeMap, BTreeSet};

const ORIGINAL: &[u8] = &[0x11; 8192];
const REPLACEMENT: &[u8] = &[0x22; 9001];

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

fn stored_records(engine: &Engine) -> BTreeMap<Vec<u8>, Vec<u8>> {
    let mut records = BTreeMap::new();
    engine
        .meta_store
        .iterator()
        .iterate([], |key, value| {
            records.insert(key.to_vec(), value.to_vec());
            Ok(())
        })
        .unwrap();
    records
}

#[test]
fn discard_active_batch_preserves_committed_data_and_other_pending_writes() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        prefix_len: 2,
        use_direct_io_for_wal: true,
        ..Default::default()
    };
    let engine = Engine::open(&config).unwrap();
    let committed = engine
        .update(b"a:append", &mut put_request(ORIGINAL, false))
        .unwrap();
    let mut append = put_request(REPLACEMENT, false);
    append.is_put = false;
    append.offset = ORIGINAL.len() as _;
    let appended = engine.update_chunk(b"a:append", &mut append).unwrap();
    assert_eq!(appended.meta().pos, committed.meta().pos);
    let created = engine
        .update_chunk(b"a:new", &mut put_request(REPLACEMENT, false))
        .unwrap();
    let keep = engine
        .update_chunk(b"a:keep", &mut put_request(b"keep", true))
        .unwrap();
    engine
        .persist_chunks(&[&appended, &created, &keep], true, &mut Default::default())
        .unwrap();
    let mut expected = stored_records(&engine);
    for id in [b"a:append".as_slice(), b"a:new"] {
        assert!(expected
            .remove(MetaKey::writing_chunk_key(id).as_ref())
            .is_some());
    }
    let reader = pending_reader(&engine, b"a:new");
    engine.discard_chunks(vec![appended, created]).unwrap();
    assert_eq!(stored_records(&engine), expected);
    assert_content(&reader, REPLACEMENT);
    assert_content(&pending_reader(&engine, b"a:append"), ORIGINAL);
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL * 2);
    drop(reader);
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);
    let keep_meta = keep.meta().clone();
    let remaining = vec![(Bytes::from(b"a:keep".as_slice()), keep_meta)];
    assert_eq!(engine.query_uncommitted_chunks(b"a:").unwrap(), remaining);
    drop(keep);
    drop(committed);
    drop(engine);

    config.create = false;
    let engine = Engine::open(&config).unwrap();
    assert_eq!(engine.query_uncommitted_chunks(b"a:").unwrap(), remaining);
    assert_content(&engine.get(b"a:append").unwrap().unwrap(), ORIGINAL);
    assert!(engine.get(b"a:new").unwrap().is_none());
}

#[test]
fn discard_recovered_prefix_preserves_committed_records_and_dirty_markers() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        prefix_len: 2,
        use_direct_io_for_wal: true,
        ..Default::default()
    };
    let committed_ids: [&[u8]; 4] = [b"a:cow", b"a:append", b"a:inline", b"a:delete"];
    let discarded_ids: [&[u8]; 6] = [
        b"a:new_disk",
        b"a:new_inline",
        b"a:cow",
        b"a:append",
        b"a:inline",
        b"a:delete",
    ];
    let engine = Engine::open(&config).unwrap();
    let committed_metas: Vec<_> = committed_ids
        .iter()
        .map(|id| {
            engine
                .update(id, &mut put_request(ORIGINAL, false))
                .unwrap()
                .meta()
                .clone()
        })
        .collect();
    let mut pending = Vec::new();
    for id in discarded_ids {
        let inline = id == b"a:new_inline" || id == b"a:inline";
        let mut req = put_request(
            if inline {
                b"pending inline"
            } else {
                REPLACEMENT
            },
            inline,
        );
        if id == b"a:append" {
            req.is_put = false;
            req.offset = ORIGINAL.len() as _;
        } else if id == b"a:delete" {
            req.is_remove = true;
        }
        let write = engine.update_chunk(id, &mut req).unwrap();
        if id == b"a:cow" {
            assert_ne!(write.meta().pos, committed_metas[0].pos);
        } else if id == b"a:append" {
            assert_eq!(write.meta().pos, committed_metas[1].pos);
        } else if id == b"a:delete" {
            assert_eq!(write.meta().pos, committed_metas[3].pos);
        }
        pending.push(write);
    }
    pending.push(
        engine
            .update_chunk(b"b:keep", &mut put_request(REPLACEMENT, false))
            .unwrap(),
    );
    engine
        .persist_chunks(
            &pending.iter().collect::<Vec<_>>(),
            true,
            &mut Default::default(),
        )
        .unwrap();
    drop(pending);
    drop(engine);

    // Reopen with no surviving references to simulate startup recovery.
    config.create = false;
    let engine = Engine::open(&config).unwrap();
    assert_eq!(engine.query_uncommitted_chunks(b"a:").unwrap().len(), 6);
    assert_eq!(engine.query_uncommitted_chunks(b"b:").unwrap().len(), 1);
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL * 7);
    let dirty_before: BTreeSet<_> = engine
        .meta_store
        .query_dirty_chunks()
        .unwrap()
        .into_iter()
        .collect();
    assert!(!dirty_before.is_empty());
    let mut expected_records = stored_records(&engine);
    for id in discarded_ids {
        assert!(expected_records
            .remove(MetaKey::writing_chunk_key(id).as_ref())
            .is_some());
    }

    assert_eq!(engine.discard_uncommitted_chunks(b"a:").unwrap(), 6);
    assert!(!engine.writing_list.contains_key(b"a:".as_slice()));
    assert_eq!(stored_records(&engine), expected_records);
    assert_eq!(
        engine
            .meta_store
            .query_dirty_chunks()
            .unwrap()
            .into_iter()
            .collect::<BTreeSet<_>>(),
        dirty_before
    );
    assert_eq!(
        engine.meta_store.query_used_size(b"a:").unwrap(),
        CHUNK_SIZE_SMALL.0 * 4
    );
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL * 5);
    assert_eq!(engine.discard_uncommitted_chunks(b"a:").unwrap(), 0);
    assert_eq!(engine.discard_uncommitted_chunks(b"z:").unwrap(), 0);
    assert!(!engine.writing_list.contains_key(b"z:".as_slice()));
    for (id, meta) in committed_ids.iter().zip(&committed_metas) {
        let committed = engine.get(id).unwrap().unwrap();
        assert_eq!(committed.meta(), meta);
        assert_content(&committed, ORIGINAL);
        assert_eq!(pending_reader(&engine, id).meta(), meta);
    }
    for id in [b"a:new_disk".as_slice(), b"a:new_inline".as_slice()] {
        assert!(engine.get(id).unwrap().is_none());
    }
    assert_content(&pending_reader(&engine, b"b:keep"), REPLACEMENT);
    drop(engine);

    let engine = Engine::open(&config).unwrap();
    assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
    assert_eq!(engine.query_uncommitted_chunks(b"b:").unwrap().len(), 1);
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL * 5);
    assert_eq!(stored_records(&engine), expected_records);
    for (id, meta) in committed_ids.iter().zip(&committed_metas) {
        let committed = engine.get(id).unwrap().unwrap();
        assert_eq!(committed.meta(), meta);
        assert_content(&committed, ORIGINAL);
    }
    engine.handle_uncommitted_chunks(b"b:", 7).unwrap();
    assert_content(&engine.get(b"b:keep").unwrap().unwrap(), REPLACEMENT);
}

#[test]
fn discarded_recovered_slot_waits_for_last_reader_before_reuse() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    };
    let engine = Engine::open(&config).unwrap();
    let pending = engine
        .update_chunk(b"pending", &mut put_request(REPLACEMENT, false))
        .unwrap();
    let pending_pos = pending.meta().pos;
    engine
        .persist_chunks(&[&pending], true, &mut Default::default())
        .unwrap();
    drop(pending);
    drop(engine);

    config.create = false;
    let engine = Engine::open(&config).unwrap();
    let reader = pending_reader(&engine, b"pending");
    assert_eq!(reader.meta().pos, pending_pos);
    assert_eq!(engine.discard_uncommitted_chunks(&[]).unwrap(), 1);
    assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
    assert!(engine.get(b"pending").unwrap().is_none());
    assert_content(&reader, REPLACEMENT);
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);

    let probe = engine
        .update_chunk(b"probe", &mut put_request(ORIGINAL, false))
        .unwrap();
    assert_ne!(probe.meta().pos, pending_pos);
    drop(probe);
    drop(reader);
    assert_eq!(occupied_size(&engine), Size::zero());
    assert_eq!(engine.used_size().position_count, 0);

    let probe = engine
        .update_chunk(b"probe", &mut put_request(ORIGINAL, false))
        .unwrap();
    assert_eq!(probe.meta().pos, pending_pos);
    assert_content(&probe.chunk, ORIGINAL);
    drop(probe);
    drop(engine);

    let engine = Engine::open(&config).unwrap();
    assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
    assert_eq!(occupied_size(&engine), Size::zero());
}

#[test]
fn discard_rejects_invalid_prefixes_and_active_writers_without_partial_changes() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        prefix_len: 2,
        ..Default::default()
    })
    .unwrap();
    let inactive = engine
        .update_chunk(b"a:inactive", &mut put_request(b"inactive", true))
        .unwrap();
    let active = engine
        .update_chunk(b"a:active", &mut put_request(b"active", true))
        .unwrap();
    let other = engine
        .update_chunk(b"b:active", &mut put_request(b"other", true))
        .unwrap();
    engine
        .persist_chunks(&[&inactive, &active, &other], true, &mut Default::default())
        .unwrap();
    drop(inactive);
    let before = stored_records(&engine);

    for prefix in [b"".as_slice(), b"a".as_slice(), b"a:active".as_slice()] {
        assert!(matches!(
            engine.discard_uncommitted_chunks(prefix),
            Err(Error::InvalidArg(_))
        ));
        assert_eq!(stored_records(&engine), before);
        assert_eq!(engine.query_uncommitted_chunks(b"a:").unwrap().len(), 2);
    }
    assert!(engine.discard_uncommitted_chunks(b"a:").is_err());
    assert_eq!(stored_records(&engine), before);
    assert_eq!(engine.query_uncommitted_chunks(b"a:").unwrap().len(), 2);
    assert_content(&active.chunk, b"active");

    // Dropping the target writer permits discard; another prefix's live
    // writer must not prevent it or lose its ability to commit afterward.
    drop(active);
    assert_eq!(engine.discard_uncommitted_chunks(b"a:").unwrap(), 2);
    assert_eq!(engine.query_uncommitted_chunks(b"b:").unwrap().len(), 1);
    let committed = engine.commit_chunk(other, true).unwrap();
    assert_content(&committed, b"other");
    assert!(engine.get(b"a:inactive").unwrap().is_none());
    assert!(engine.get(b"a:active").unwrap().is_none());
}

#[test]
fn discard_recovered_append_after_compaction_releases_only_old_position() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    };
    let engine = Engine::open(&config).unwrap();
    let old = engine
        .update(b"chunk", &mut put_request(ORIGINAL, false))
        .unwrap();
    let old_pos = old.meta().pos;
    let mut append = put_request(REPLACEMENT, false);
    append.is_put = false;
    append.offset = ORIGINAL.len() as _;
    let pending = engine.update_chunk(b"chunk", &mut append).unwrap();
    assert_eq!(pending.meta().pos, old_pos);
    engine
        .persist_chunks(&[&pending], true, &mut Default::default())
        .unwrap();
    let moved = engine.move_chunk(b"chunk", Some(old_pos)).unwrap().unwrap();
    let moved_meta = moved.meta().clone();
    assert_ne!(moved_meta.pos, old_pos);
    drop(moved);
    drop(pending);
    drop(old);
    drop(engine);

    config.create = false;
    let engine = Engine::open(&config).unwrap();
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL * 2);
    assert_eq!(engine.discard_uncommitted_chunks(&[]).unwrap(), 1);
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);
    engine.meta_cache.entry_by_ref(b"chunk".as_slice()).remove();
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);
    assert_eq!(engine.used_size().position_count, 0);

    let committed = engine.get(b"chunk").unwrap().unwrap();
    assert_eq!(committed.meta(), &moved_meta);
    assert_content(&committed, ORIGINAL);
    let probe = engine
        .update_chunk(b"probe", &mut put_request(REPLACEMENT, false))
        .unwrap();
    assert_eq!(probe.meta().pos, old_pos);
    assert_ne!(probe.meta().pos, committed.meta().pos);
    drop(probe);
    drop(committed);
    drop(engine);

    let engine = Engine::open(&config).unwrap();
    assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
    assert_eq!(occupied_size(&engine), CHUNK_SIZE_SMALL);
    assert_content(&engine.get(b"chunk").unwrap().unwrap(), ORIGINAL);
}
