mod common;

use chunk_engine::{
    AlignedBuffer, Chunk, ChunkArc, ChunkOwner, Engine, EngineConfig, Error, MetaKey,
    ReferenceKind, RocksDB, UpdateReq,
};
use derse::Serialize;
use std::sync::Arc;

const DATA_LEN: usize = 8192;

fn config(dir: &tempfile::TempDir, create: bool) -> EngineConfig {
    EngineConfig {
        path: dir.path().into(),
        create,
        prefix_len: 1,
        meta_cache_max_size: 1,
        ..Default::default()
    }
}

fn write(engine: &Engine, id: &[u8], data: &[u8], offset: u32) -> ChunkArc {
    let mut req = UpdateReq {
        offset,
        length: data.len() as u32,
        data: data.as_ptr() as u64,
        checksum: crc32c::crc32c(data),
        use_normal_fd: true,
        ..Default::default()
    };
    let writing = engine.update_chunk(id, &mut req).unwrap();
    engine
        .persist_chunks(&[&writing], false, &mut Default::default())
        .unwrap();
    engine.commit_chunk(writing, false).unwrap()
}

fn assert_contents(chunk: &Chunk, expected: &[u8]) {
    assert_eq!(chunk.meta().len as usize, expected.len());
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    let mut actual = AlignedBuffer::new(expected.len());
    chunk.pread(&mut actual, 0, true).unwrap();
    assert_eq!(&actual[..], expected);
}

fn evict_naturally(engine: &Engine, id: &[u8]) {
    // Each of the 256 shards has capacity one. Insert other committed entries
    // until one reaches this shard. Inline chunks avoid changing disk-position
    // counters; peek observes eviction without refreshing the target's LRU age.
    for index in 0..16_384 {
        if engine.meta_cache.peek(id).is_none() {
            return;
        }
        let cold_id = format!("cold/{index}");
        let data = [0x5a];
        let mut req = UpdateReq {
            inline_chunk: true,
            length: data.len() as u32,
            data: data.as_ptr() as u64,
            checksum: crc32c::crc32c(&data),
            ..Default::default()
        };
        let writing = engine.update_chunk(cold_id.as_bytes(), &mut req).unwrap();
        engine
            .persist_chunks(&[&writing], false, &mut Default::default())
            .unwrap();
        engine.commit_chunk(writing, false).unwrap();
    }
    panic!("target metadata was not evicted by cold chunk accesses");
}

fn persist_aborted_append(engine: &Engine, id: &[u8], data: &[u8]) {
    let mut req = UpdateReq {
        offset: DATA_LEN as u32,
        length: data.len() as u32,
        data: data.as_ptr() as u64,
        checksum: crc32c::crc32c(data),
        use_normal_fd: true,
        ..Default::default()
    };
    let committed = engine.get(id).unwrap().unwrap();
    let writing = engine.update_chunk(id, &mut req).unwrap();
    assert_eq!(writing.meta().pos, committed.meta().pos);
    assert_eq!(req.copy_on_write_times, 0);
    engine
        .persist_chunks(&[&writing], false, &mut Default::default())
        .unwrap();
    drop(writing);
    assert_eq!(engine.query_uncommitted_chunks(&id[..1]).unwrap().len(), 1);
}

#[test]
fn held_chunk_survives_natural_metadata_eviction_and_reload() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/held";
    let data = [0x37; DATA_LEN];
    let held = write(&engine, id, &data, 0);
    let pos = held.meta().pos;
    assert_eq!(engine.used_size().position_rc, 1);

    evict_naturally(&engine, id);
    assert_eq!(engine.used_size().position_rc, 1);
    let reloaded = engine.get(id).unwrap().unwrap();
    assert!(!Arc::ptr_eq(&held, &reloaded));
    assert_eq!(reloaded.meta().pos, held.meta().pos);
    assert_eq!(engine.used_size().position_rc, 2);
    assert_contents(&held, &data);
    assert_contents(&reloaded, &data);

    drop(held);
    assert_eq!(engine.used_size().position_rc, 1);
    drop(reloaded);
    evict_naturally(&engine, id);
    assert_eq!(engine.used_size().position_rc, 0);
    let allocator = engine.allocators.select_by_pos(pos).unwrap();
    let mut pending = Vec::new();
    for index in 0..255 {
        let id = format!("b/pending/{index}");
        pending.push(
            allocator
                .allocate(ChunkOwner::from_chunk_id(id.as_bytes()), false)
                .unwrap(),
        );
    }
    // A committed position remains occupied even when its last in-memory
    // reference and owner fingerprint disappear from the live-position table.
    assert!(matches!(
        allocator.allocate(ChunkOwner::from_chunk_id(b"b/overflow"), false),
        Err(Error::NoSpace)
    ));
    drop(pending);
    assert_contents(&engine.get(id).unwrap().unwrap(), &data);
}

#[test]
fn aborted_in_place_append_allows_committed_reload_and_later_commit() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/append";
    let original = [0x41; DATA_LEN];
    let appended = [0x62; DATA_LEN];
    drop(write(&engine, id, &original, 0));
    persist_aborted_append(&engine, id, &appended);
    evict_naturally(&engine, id);
    // Only the aborted writing-list holder remains: no hot-cache Arc is needed.
    assert_eq!(engine.used_size().position_rc, 1);
    let old_version = engine.get(id).unwrap().unwrap();
    assert_contents(&old_version, &original);

    let recovered = engine.handle_uncommitted_chunks(b"a", 9).unwrap();
    assert_eq!(recovered.len(), 1);
    assert!(engine.query_uncommitted_chunks(b"a").unwrap().is_empty());
    let committed = engine.get(id).unwrap().unwrap();
    assert_eq!(committed.meta().pos, old_version.meta().pos);
    assert_eq!(committed.meta().chunk_ver, old_version.meta().chunk_ver + 1);
    assert_eq!(committed.meta().chain_ver, 9);
    assert_contents(&old_version, &original);
    assert_contents(&committed, &[original.as_slice(), &appended].concat());
}

#[test]
fn recovered_in_place_append_allows_eviction_before_recovery_commit() {
    let dir = tempfile::tempdir().unwrap();
    let id = b"a/recovered";
    let original = [0x73; DATA_LEN];
    let appended = [0x24; DATA_LEN];
    {
        let engine = Engine::open(&config(&dir, true)).unwrap();
        drop(write(&engine, id, &original, 0));
        persist_aborted_append(&engine, id, &appended);
    }

    let engine = Engine::open(&config(&dir, false)).unwrap();
    evict_naturally(&engine, id);
    let old_version = engine.get(id).unwrap().unwrap();
    assert_contents(&old_version, &original);
    assert_eq!(engine.handle_uncommitted_chunks(b"a", 11).unwrap().len(), 1);
    assert!(engine.query_uncommitted_chunks(b"a").unwrap().is_empty());
    let committed = engine.get(id).unwrap().unwrap();
    assert_eq!(committed.meta().pos, old_version.meta().pos);
    assert_eq!(committed.meta().chain_ver, 11);
    assert_contents(&committed, &[original.as_slice(), &appended].concat());
}

fn assert_delayed_reuse(engine: &Engine, held: ChunkArc, free_slots: usize) {
    let pos = held.meta().pos;
    let allocator = engine.allocators.select_by_pos(pos).unwrap();
    let mut pending = Vec::new();
    // Fill the rest of the single preallocated group, so the held position
    // would be the only candidate if it were incorrectly made available.
    for index in 0..free_slots {
        let id = format!("b/pending/{index}");
        let chunk = allocator
            .allocate(ChunkOwner::from_chunk_id(id.as_bytes()), false)
            .unwrap();
        assert_ne!(chunk.meta().pos, pos);
        pending.push(chunk);
    }
    let new_owner = ChunkOwner::from_chunk_id(b"b/reused");
    assert!(matches!(
        allocator.allocate(new_owner, false),
        Err(Error::NoSpace)
    ));
    assert_contents(&held, &[0x55; DATA_LEN]);

    drop(held);
    let replacement = allocator.allocate(new_owner, false).unwrap();
    assert_eq!(replacement.meta().pos, pos);
    assert_eq!(replacement.owner(), new_owner);
}

#[test]
fn removed_position_is_not_reallocated_until_last_holder_drops() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/removed";
    let held = write(&engine, id, &[0x55; DATA_LEN], 0);
    drop(engine.remove(id).unwrap());
    assert!(engine.get(id).unwrap().is_none());
    assert_delayed_reuse(&engine, held, 255);

    drop(write(&engine, id, &[0x55; DATA_LEN], 0));
    evict_naturally(&engine, id);
    assert_eq!(engine.used_size().position_rc, 0);
    drop(engine.remove(id).unwrap());
    assert!(engine.get(id).unwrap().is_none());
    assert_eq!(engine.used_size().position_rc, 0);
}

#[test]
fn copy_on_write_keeps_old_position_reserved_until_last_holder_drops() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/cow";
    let held = write(&engine, id, &[0x55; DATA_LEN], 0);
    let replacement = write(&engine, id, &[0xaa; DATA_LEN], 0);
    assert_ne!(replacement.meta().pos, held.meta().pos);
    assert_contents(&replacement, &[0xaa; DATA_LEN]);
    assert_delayed_reuse(&engine, held, 254);
    assert_contents(&engine.get(id).unwrap().unwrap(), &[0xaa; DATA_LEN]);
}

#[test]
fn recovered_copy_on_write_survives_two_restarts_and_delays_old_position_reuse() {
    let dir = tempfile::tempdir().unwrap();
    let id = b"a/recovered_cow";
    let original = [0x55; DATA_LEN];
    let replacement = [0xaa; DATA_LEN];
    let (old_pos, pending_pos) = {
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let old = write(&engine, id, &original, 0);
        let mut req = UpdateReq {
            length: replacement.len() as u32,
            data: replacement.as_ptr() as u64,
            checksum: crc32c::crc32c(&replacement),
            use_normal_fd: true,
            ..Default::default()
        };
        let writing = engine.update_chunk(id, &mut req).unwrap();
        assert_ne!(writing.meta().pos, old.meta().pos);
        assert_eq!(req.copy_on_write_times, 1);
        engine
            .persist_chunks(&[&writing], false, &mut Default::default())
            .unwrap();
        let positions = (old.meta().pos, writing.meta().pos);
        drop(writing);
        positions
    };

    {
        let engine = Engine::open(&config(&dir, false)).unwrap();
        let old = engine.get(id).unwrap().unwrap();
        assert_eq!(old.meta().pos, old_pos);
        assert_contents(&old, &original);
        let pending = engine.query_uncommitted_chunks(b"a").unwrap();
        assert_eq!(pending.len(), 1);
        assert_eq!(pending[0].0.as_slice(), id);
        assert_eq!(pending[0].1.pos, pending_pos);
        // Close after recovery has cleared its temporary on-disk reservation,
        // leaving the uncommitted WAL entry for the next restart to recover.
    }

    let engine = Engine::open(&config(&dir, false)).unwrap();
    let old = engine.get(id).unwrap().unwrap();
    assert_eq!(old.meta().pos, old_pos);
    assert_contents(&old, &original);
    let pending = engine.query_uncommitted_chunks(b"a").unwrap();
    assert_eq!(pending.len(), 1);
    assert_eq!(pending[0].0.as_slice(), id);
    assert_eq!(pending[0].1.pos, pending_pos);

    assert_eq!(engine.handle_uncommitted_chunks(b"a", 13).unwrap().len(), 1);
    assert!(engine.query_uncommitted_chunks(b"a").unwrap().is_empty());
    let committed = engine.get(id).unwrap().unwrap();
    assert_eq!(committed.meta().pos, pending_pos);
    assert_eq!(committed.meta().chain_ver, 13);
    assert_contents(&committed, &replacement);
    assert_delayed_reuse(&engine, old, 254);
    assert_contents(&engine.get(id).unwrap().unwrap(), &replacement);
}

#[test]
fn different_prefix_owner_is_rejected_without_changing_reference_counts() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/same_suffix";
    let other_id = b"b/same_suffix";
    let held = write(&engine, id, &[0x55; DATA_LEN], 0);
    let owner = ChunkOwner::from_chunk_id(id);
    let other_owner = ChunkOwner::from_chunk_id(other_id);
    assert_ne!(owner, other_owner);
    let before = engine.used_size();

    for kind in [
        ReferenceKind::Persisted,
        ReferenceKind::Shared,
        ReferenceKind::Recovered,
    ] {
        assert!(matches!(
            engine
                .allocators
                .reference(other_owner, held.meta().clone(), kind),
            Err(Error::MetaError(_))
        ));
        assert_eq!(engine.used_size(), before);
    }
    let shared = engine
        .allocators
        .reference(owner, held.meta().clone(), ReferenceKind::Shared)
        .unwrap();
    assert_contents(&shared, &[0x55; DATA_LEN]);
    drop(shared);
    assert_eq!(engine.used_size(), before);
}

#[test]
fn metadata_with_another_live_chunks_position_is_rejected() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/same_suffix";
    let other_id = b"b/same_suffix";
    assert_ne!(
        ChunkOwner::from_chunk_id(id),
        ChunkOwner::from_chunk_id(other_id)
    );
    let held = write(&engine, id, &[0x55; DATA_LEN], 0);
    let meta = held.meta().clone();
    evict_naturally(&engine, id);
    assert_eq!(engine.used_size().position_rc, 1);

    // The held Chunk keeps its owner fingerprint after metadata eviction.
    // A forged primary record must fail against that live owner without a
    // reverse-index lookup, leaving the original reference and data intact.
    let mut batch = RocksDB::new_write_batch();
    let bytes = meta.serialize::<derse::DownwardBytes>().unwrap();
    batch.put(
        MetaKey::chunk_meta_key(other_id, engine.prefix_len),
        bytes.as_ref(),
    );
    engine.meta_store.write(batch, false).unwrap();
    let before = engine.used_size();
    assert!(matches!(engine.get(other_id), Err(Error::MetaError(_))));
    assert_eq!(engine.used_size(), before);
    assert!(engine.meta_cache.peek(other_id.as_slice()).is_none());
    assert_contents(&held, &[0x55; DATA_LEN]);
    assert_contents(&engine.get(id).unwrap().unwrap(), &[0x55; DATA_LEN]);

    let mut batch = RocksDB::new_write_batch();
    batch.delete(MetaKey::chunk_meta_key(other_id, engine.prefix_len));
    engine.meta_store.write(batch, false).unwrap();
}

#[test]
fn cold_metadata_load_does_not_require_reverse_mapping() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/missing_reverse";
    let held = write(&engine, id, &[0x55; DATA_LEN], 0);
    let pos = held.meta().pos;
    drop(held);
    evict_naturally(&engine, id);
    assert_eq!(engine.used_size().position_rc, 0);

    let mut batch = RocksDB::new_write_batch();
    batch.delete(MetaKey::pos_to_chunk_key(pos));
    engine.meta_store.write(batch, false).unwrap();
    let before = engine.used_size();
    let reloaded = engine.get(id).unwrap().unwrap();
    assert_eq!(reloaded.meta().pos, pos);
    assert_contents(&reloaded, &[0x55; DATA_LEN]);
    assert_eq!(engine.used_size().position_rc, 1);
    assert_eq!(engine.used_size().reserved_size, before.reserved_size);

    // Restore the deliberately removed mapping before normal cleanup; cold
    // reads do not consult it, but recovery and compaction still rely on it.
    let mut batch = RocksDB::new_write_batch();
    batch.put(MetaKey::pos_to_chunk_key(pos), id);
    engine.meta_store.write(batch, false).unwrap();
    drop(reloaded);
    evict_naturally(&engine, id);
    assert_eq!(engine.used_size(), before);
}

#[test]
fn wrong_owner_in_metadata_cache_cannot_read_update_or_remove_another_chunk() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/cache_owner";
    let other_id = b"b/cache_owner";
    let original = write(&engine, id, &[0x31; DATA_LEN], 0);
    let other = write(&engine, other_id, &[0x72; DATA_LEN], 0);
    let original_meta = engine.meta_store.get_chunk_meta(id).unwrap();
    let other_meta = engine.meta_store.get_chunk_meta(other_id).unwrap();

    engine
        .meta_cache
        .entry_by_ref(id.as_slice())
        .insert(other.clone());
    assert!(matches!(engine.get(id), Err(Error::MetaError(_))));
    let new_data = [0x99; DATA_LEN];
    let mut req = UpdateReq {
        length: new_data.len() as u32,
        data: new_data.as_ptr() as u64,
        checksum: crc32c::crc32c(&new_data),
        use_normal_fd: true,
        ..Default::default()
    };
    assert!(matches!(
        engine.update_chunk(id, &mut req),
        Err(Error::MetaError(_))
    ));
    assert!(matches!(
        engine.batch_remove(b"a", u64::MAX),
        Err(Error::MetaError(_))
    ));
    assert_eq!(engine.meta_store.get_chunk_meta(id).unwrap(), original_meta);
    assert_eq!(
        engine.meta_store.get_chunk_meta(other_id).unwrap(),
        other_meta
    );
    assert_contents(&original, &[0x31; DATA_LEN]);
    assert_contents(&other, &[0x72; DATA_LEN]);

    // Remove only the deliberately corrupted entry, then verify both genuine
    // persisted records still resolve to the correct data and position owner.
    engine.meta_cache.remove(id.as_slice());
    assert_contents(&engine.get(id).unwrap().unwrap(), &[0x31; DATA_LEN]);
    assert_contents(&engine.get(other_id).unwrap().unwrap(), &[0x72; DATA_LEN]);
}

#[test]
fn writing_chunk_with_changed_id_is_rejected_before_persist_or_commit() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a/writing_owner";
    let other_id = b"b/writing_owner";
    let original = write(&engine, id, &[0x43; DATA_LEN], 0);
    let other = write(&engine, other_id, &[0x86; DATA_LEN], 0);
    let original_meta = engine.meta_store.get_chunk_meta(id).unwrap();
    let other_meta = engine.meta_store.get_chunk_meta(other_id).unwrap();
    let new_data = [0xe1; DATA_LEN];
    let mut req = UpdateReq {
        length: new_data.len() as u32,
        data: new_data.as_ptr() as u64,
        checksum: crc32c::crc32c(&new_data),
        use_normal_fd: true,
        ..Default::default()
    };
    let mut writing = engine.update_chunk(id, &mut req).unwrap();
    assert_ne!(writing.meta().pos, original.meta().pos);
    writing.chunk_id = other_id.as_slice().into();

    assert!(matches!(
        engine.persist_chunks(&[&writing], false, &mut Default::default()),
        Err(Error::MetaError(_))
    ));
    // Inspect the actual WAL keyspace: an error must not leave a durable write
    // under either ID that could be committed during the next engine recovery.
    let mut it = engine.meta_store.iterator();
    let writing_prefix = MetaKey::writing_chunk_key_prefix();
    it.seek(&writing_prefix).unwrap();
    assert!(!it
        .key()
        .is_some_and(|key| key.starts_with(writing_prefix.as_ref())));
    assert!(matches!(
        engine.commit_chunk(writing, false),
        Err(Error::MetaError(_))
    ));
    assert_eq!(engine.meta_store.get_chunk_meta(id).unwrap(), original_meta);
    assert_eq!(
        engine.meta_store.get_chunk_meta(other_id).unwrap(),
        other_meta
    );
    assert!(engine.query_uncommitted_chunks(b"a").unwrap().is_empty());
    assert!(engine.query_uncommitted_chunks(b"b").unwrap().is_empty());
    assert_contents(&original, &[0x43; DATA_LEN]);
    assert_contents(&other, &[0x86; DATA_LEN]);
    assert_contents(&engine.get(id).unwrap().unwrap(), &[0x43; DATA_LEN]);
    assert_contents(&engine.get(other_id).unwrap().unwrap(), &[0x86; DATA_LEN]);
}
