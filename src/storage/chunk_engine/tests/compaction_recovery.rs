mod common;

use chunk_engine::*;

const ID: &[u8] = b"p:chunk";
const PREFIX: &[u8] = b"p:";
const ORIGINAL: &[u8] = &[0x11; 8192];

#[derive(Clone, Copy, Debug)]
enum PendingWrite {
    Append,
    CopyOnWrite,
    Inline,
    Delete,
}

fn put_request(data: &[u8]) -> UpdateReq {
    UpdateReq {
        data: data.as_ptr() as _,
        length: data.len() as _,
        is_put: true,
        without_checksum: true,
        use_normal_fd: true,
        ..Default::default()
    }
}

fn prepare_pending(engine: &Engine, case: PendingWrite) -> (WritingChunk, Position, Vec<u8>) {
    let original = engine.update(ID, &mut put_request(ORIGINAL)).unwrap();
    let source = original.meta().pos;
    let data = vec![
        0x22;
        match case {
            PendingWrite::Append => 3073,
            PendingWrite::CopyOnWrite => 9001,
            PendingWrite::Inline => 47,
            PendingWrite::Delete => 0,
        }
    ];
    let mut req = put_request(&data);
    match case {
        PendingWrite::Append => {
            req.is_put = false;
            req.offset = ORIGINAL.len() as _;
        }
        PendingWrite::CopyOnWrite => {}
        PendingWrite::Inline => req.inline_chunk = true,
        PendingWrite::Delete => req.is_remove = true,
    }
    let pending = engine.update_chunk(ID, &mut req).unwrap();
    match case {
        PendingWrite::Append | PendingWrite::Delete => assert_eq!(pending.meta().pos, source),
        PendingWrite::CopyOnWrite => {
            assert_ne!(pending.meta().pos, source);
            assert!(!pending.meta().pos.is_null());
        }
        PendingWrite::Inline => assert!(pending.meta().pos.is_null()),
    }
    let expected = match case {
        PendingWrite::Append => [ORIGINAL, data.as_slice()].concat(),
        PendingWrite::Delete => ORIGINAL.to_vec(),
        _ => data,
    };
    (pending, source, expected)
}

fn raw_value(engine: &Engine, key: &MetaKey) -> Option<Vec<u8>> {
    let mut it = engine.meta_store.iterator();
    it.seek(key).unwrap();
    (it.key() == Some(key.as_ref())).then(|| it.value().unwrap().to_vec())
}

fn assert_data(chunk: &Chunk, expected: &[u8]) {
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

fn assert_position(engine: &Engine, pos: Position, committed: bool) {
    let owner = raw_value(engine, &MetaKey::pos_to_chunk_key(pos));
    assert_eq!(owner.as_deref(), committed.then_some(ID), "{pos:?}");
    let bits = raw_value(engine, &MetaKey::group_bits_key(pos.group_id()));
    if pos.is_null() {
        assert!(bits.is_none());
    } else {
        let occupied =
            bits.is_some_and(|value| GroupState::from(&value).unwrap().check(pos.index()));
        assert_eq!(occupied, committed, "{pos:?}");
    }
}

fn assert_pending(engine: &Engine, meta: &ChunkMeta, data: &[u8], case: PendingWrite) {
    assert_eq!(engine.query_uncommitted_chunks(PREFIX).unwrap().len(), 1);
    let list = engine.writing_list.get(PREFIX).unwrap();
    let holder = list.get(ID).unwrap();
    assert_eq!(holder.is_remove, matches!(case, PendingWrite::Delete));
    assert_eq!(holder.chunk.meta(), meta);
    assert_data(&holder.chunk, data);
}

fn assert_final(
    engine: &Engine,
    case: PendingWrite,
    pending_meta: &ChunkMeta,
    expected: &[u8],
    source: Position,
    moved: Position,
) {
    assert!(raw_value(engine, &MetaKey::writing_chunk_key(ID)).is_none());
    assert!(engine.query_uncommitted_chunks(PREFIX).unwrap().is_empty());
    let current = engine.get(ID).unwrap();
    let final_pos = if matches!(case, PendingWrite::Delete) {
        assert!(current.is_none());
        None
    } else {
        let current = current.unwrap();
        assert_data(&current, expected);
        assert_eq!(current.meta().pos, pending_meta.pos);
        assert_eq!(current.meta().chunk_ver, pending_meta.chunk_ver);
        assert_eq!(current.meta().etag, pending_meta.etag);
        assert!(!current.meta().uncommitted);
        (!current.is_inline()).then_some(current.meta().pos)
    };
    for pos in [source, moved, pending_meta.pos, Position::null()] {
        assert_position(engine, pos, final_pos == Some(pos));
    }
    let size = if final_pos.is_some() {
        CHUNK_SIZE_SMALL
    } else {
        Size::zero()
    };
    let used = engine.used_size();
    assert_eq!(used.allocated_size - used.reserved_size, size);
    assert_eq!(engine.meta_store.query_used_size(PREFIX).unwrap(), size.0);
}

fn check_recovery(case: PendingWrite) {
    let dir = tempfile::tempdir().unwrap();
    let mut config = EngineConfig {
        path: dir.path().into(),
        create: true,
        prefix_len: PREFIX.len(),
        ..Default::default()
    };
    let engine = Engine::open(&config).unwrap();
    let (pending, source, expected) = prepare_pending(&engine, case);
    let pending_meta = pending.meta().clone();
    engine
        .persist_chunks(&[&pending], true, &mut Default::default())
        .unwrap();
    let wal = raw_value(&engine, &MetaKey::writing_chunk_key(ID)).unwrap();
    let moved = engine.move_chunk(ID, Some(source)).unwrap().unwrap();
    let moved_meta = moved.meta().clone();
    assert_ne!(moved_meta.pos, source);
    assert_ne!(moved_meta.pos, pending_meta.pos);
    assert_data(&moved, ORIGINAL);
    assert_pending(&engine, &pending_meta, &expected, case);
    assert_eq!(
        raw_value(&engine, &MetaKey::writing_chunk_key(ID)),
        Some(wal.clone())
    );
    drop(moved);
    drop(pending);
    drop(engine);

    // Reopens simulate new-process metadata recovery, not a power-loss test.
    // No Chunk or WritingChunk reference survives an engine lifetime here.
    config.create = false;
    for _ in 0..2 {
        let engine = Engine::open(&config).unwrap();
        assert_eq!(
            raw_value(&engine, &MetaKey::writing_chunk_key(ID)),
            Some(wal.clone())
        );
        let committed = engine.get(ID).unwrap().unwrap();
        assert_eq!(committed.meta(), &moved_meta);
        assert_data(&committed, ORIGINAL);
        assert_pending(&engine, &pending_meta, &expected, case);
        assert_position(&engine, moved_meta.pos, true);
        assert_position(&engine, pending_meta.pos, false);
        // Temporary recovery mappings must not make the next recovery fail.
        drop(committed);
        drop(engine);
    }

    let engine = Engine::open(&config).unwrap();
    engine.handle_uncommitted_chunks(PREFIX, 7).unwrap();
    assert_final(
        &engine,
        case,
        &pending_meta,
        &expected,
        source,
        moved_meta.pos,
    );
    if let Some(committed) = engine.get(ID).unwrap() {
        assert_eq!(committed.meta().chain_ver, 7);
    }
    drop(engine);

    let engine = Engine::open(&config).unwrap();
    assert_final(
        &engine,
        case,
        &pending_meta,
        &expected,
        source,
        moved_meta.pos,
    );
}

#[test]
fn compaction_preserves_pending_append_through_repeated_recovery() {
    check_recovery(PendingWrite::Append);
}

#[test]
fn compaction_preserves_pending_cow_through_repeated_recovery() {
    check_recovery(PendingWrite::CopyOnWrite);
}

#[test]
fn compaction_preserves_pending_inline_and_delete_through_recovery() {
    check_recovery(PendingWrite::Inline);
    check_recovery(PendingWrite::Delete);
}

#[test]
fn foreground_commit_after_compaction_clears_only_its_pending_wal() {
    for case in [
        PendingWrite::Append,
        PendingWrite::CopyOnWrite,
        PendingWrite::Inline,
        PendingWrite::Delete,
    ] {
        for persist_before_move in [true, false] {
            let dir = tempfile::tempdir().unwrap();
            let engine = Engine::open(&EngineConfig {
                path: dir.path().into(),
                create: true,
                prefix_len: PREFIX.len(),
                ..Default::default()
            })
            .unwrap();
            let (pending, source, expected) = prepare_pending(&engine, case);
            let pending_meta = pending.meta().clone();
            if persist_before_move {
                engine
                    .persist_chunks(&[&pending], true, &mut Default::default())
                    .unwrap();
            }
            let wal_before_move = raw_value(&engine, &MetaKey::writing_chunk_key(ID));
            let moved = engine.move_chunk(ID, Some(source)).unwrap().unwrap();
            assert_data(&moved, ORIGINAL);
            let moved_pos = moved.meta().pos;
            assert_ne!(moved_pos, pending_meta.pos);
            assert_eq!(
                raw_value(&engine, &MetaKey::writing_chunk_key(ID)),
                wal_before_move
            );
            drop(moved);
            if !persist_before_move {
                engine
                    .persist_chunks(&[&pending], true, &mut Default::default())
                    .unwrap();
            }
            assert_pending(&engine, &pending_meta, &expected, case);
            assert!(raw_value(&engine, &MetaKey::writing_chunk_key(ID)).is_some());
            if persist_before_move {
                drop(engine.commit_chunk(pending, true).unwrap());
            } else {
                engine
                    .commit_chunks(vec![pending], true, &mut Default::default())
                    .unwrap();
            }
            assert_final(&engine, case, &pending_meta, &expected, source, moved_pos);
        }
    }
}
