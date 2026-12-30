mod common;

use chunk_engine::*;
use std::collections::BTreeSet;

const ID: &[u8] = b"p:dirty";
const ORIGINAL: &[u8] = &[0x11; 8192];

fn store_config(dir: &tempfile::TempDir) -> MetaStoreConfig {
    MetaStoreConfig {
        rocksdb: RocksDBConfig {
            path: dir.path().join("meta"),
            create: true,
            ..Default::default()
        },
        ..Default::default()
    }
}

fn mark(store: &MetaStore, id: &[u8]) {
    let mut batch = RocksDB::new_write_batch();
    store.add_dirty_chunk_mut(id, &mut batch);
    store.write(batch, true).unwrap();
}

fn epoch_entries(store: &MetaStore) -> Vec<(u64, Bytes)> {
    let mut entries = Vec::new();
    store
        .iterator()
        .iterate(MetaKey::dirty_chunk_epoch_key_prefix(), |key, _| {
            entries.push(MetaKey::parse_dirty_chunk_epoch_key(key)?);
            Ok(())
        })
        .unwrap();
    entries
}

fn epochs(store: &MetaStore, id: &[u8]) -> Vec<u64> {
    epoch_entries(store)
        .into_iter()
        .filter_map(|(epoch, chunk_id)| (chunk_id.as_slice() == id).then_some(epoch))
        .collect()
}

fn raw_value(store: &MetaStore, key: &MetaKey) -> Option<Vec<u8>> {
    let mut it = store.iterator();
    it.seek(key).unwrap();
    (it.key() == Some(key.as_ref())).then(|| it.value().unwrap().to_vec())
}

fn request(data: &[u8]) -> UpdateReq {
    UpdateReq {
        data: data.as_ptr() as _,
        length: data.len() as _,
        is_put: true,
        without_checksum: true,
        use_normal_fd: true,
        ..Default::default()
    }
}

fn assert_data(chunk: &Chunk, expected: &[u8]) {
    assert_eq!(chunk.meta().len as usize, expected.len());
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    let mut data = vec![0; expected.len()];
    chunk.pread(&mut data, 0, true).unwrap();
    assert_eq!(data, expected);
}

#[derive(Clone, Copy)]
enum NewWrite {
    Append,
    CopyOnWrite,
    Compaction,
}

fn check_write_after_sync(case: NewWrite) {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        prefix_len: 2,
        use_direct_io_for_wal: true,
        ..Default::default()
    })
    .unwrap();
    let original = engine.update(ID, &mut request(ORIGINAL)).unwrap();
    let old_pos = original.meta().pos;
    let old_epoch = epochs(&engine.meta_store, ID)[0];
    let data = vec![0x22; 3073];
    let expected = match case {
        NewWrite::Append => [ORIGINAL, data.as_slice()].concat(),
        NewWrite::CopyOnWrite => data.clone(),
        NewWrite::Compaction => ORIGINAL.to_vec(),
    };
    let mut pending = None;
    let mut wal = None;

    let cleared = engine
        .meta_store
        .sync_and_clear_dirty_chunks(|| {
            engine.allocators.syncfs()?;
            // Deterministically put another write to the same chunk after the
            // actual flush, before the old cleanup publishes its deletions.
            if matches!(case, NewWrite::Compaction) {
                let moved = engine.move_chunk(ID, Some(old_pos))?.unwrap();
                assert_ne!(moved.meta().pos, old_pos);
                assert_data(&moved, &expected);
            } else {
                let mut req = request(&data);
                if matches!(case, NewWrite::Append) {
                    req.is_put = false;
                    req.offset = ORIGINAL.len() as _;
                }
                let write = engine.update_chunk(ID, &mut req)?;
                assert_eq!(
                    write.meta().pos == old_pos,
                    matches!(case, NewWrite::Append)
                );
                engine.persist_chunks(&[&write], true, &mut Default::default())?;
                wal = raw_value(&engine.meta_store, &MetaKey::writing_chunk_key(ID));
                assert!(wal.is_some());
                pending = Some(write);
            }
            Ok(())
        })
        .unwrap();

    assert_eq!(cleared, 1);
    assert_eq!(engine.count_dirty_chunks().unwrap(), 1);
    let remaining = epochs(&engine.meta_store, ID);
    assert_eq!(remaining.len(), 1);
    assert!(remaining[0] > old_epoch);
    assert_eq!(
        raw_value(&engine.meta_store, &MetaKey::writing_chunk_key(ID)),
        wal
    );
    if let Some(write) = pending {
        assert_data(&write.chunk, &expected);
        assert_data(&engine.get(ID).unwrap().unwrap(), ORIGINAL);
        engine.commit_chunk(write, true).unwrap();
    }
    assert_data(&engine.get(ID).unwrap().unwrap(), &expected);
    assert_eq!(engine.sync_and_clear_dirty_chunks().unwrap(), 1);
    assert_eq!(engine.count_dirty_chunks().unwrap(), 0);
}

#[test]
fn cleanup_preserves_append_written_after_sync() {
    check_write_after_sync(NewWrite::Append);
}

#[test]
fn cleanup_preserves_cow_written_after_sync() {
    check_write_after_sync(NewWrite::CopyOnWrite);
}

#[test]
fn cleanup_preserves_compaction_written_after_sync() {
    check_write_after_sync(NewWrite::Compaction);
}

#[test]
fn delayed_old_epoch_batches_are_safe_on_both_sides_of_cleanup() {
    let dir = tempfile::tempdir().unwrap();
    let store = MetaStore::open(&store_config(&dir)).unwrap();
    mark(&store, ID);
    let old_epoch = epochs(&store, ID)[0];
    let mut before_cleanup = RocksDB::new_write_batch();
    let mut after_cleanup = RocksDB::new_write_batch();
    store.add_dirty_chunk_mut(ID, &mut before_cleanup);
    store.add_dirty_chunk_mut(ID, &mut after_cleanup);

    assert_eq!(
        store
            .sync_and_clear_dirty_chunks(|| {
                store.write(before_cleanup, true)?;
                mark(&store, ID);
                Ok(())
            })
            .unwrap(),
        1
    );
    let new_epoch = epochs(&store, ID)[0];
    assert!(new_epoch > old_epoch);
    store.write(after_cleanup, true).unwrap();
    assert_eq!(epochs(&store, ID), vec![old_epoch, new_epoch]);
    assert_eq!(store.count_dirty_chunks().unwrap(), 1);
    // A late old marker is conservative: a later cleanup consumes it along
    // with the newer marker, reporting the chunk only once.
    assert_eq!(store.sync_and_clear_dirty_chunks(|| Ok(())).unwrap(), 1);
    assert!(epoch_entries(&store).is_empty());
}

#[test]
fn overlapping_cleanups_finishing_in_reverse_order_preserve_new_writes() {
    let dir = tempfile::tempdir().unwrap();
    let store = MetaStore::open(&store_config(&dir)).unwrap();
    mark(&store, ID);
    let old_epoch = epochs(&store, ID)[0];
    // Nested callbacks deterministically model a second cleanup completing
    // while the first cleanup is still waiting for its sync operation.
    store
        .sync_and_clear_dirty_chunks(|| {
            mark(&store, ID);
            assert_eq!(
                store.sync_and_clear_dirty_chunks(|| {
                    mark(&store, ID);
                    Ok(())
                })?,
                1
            );
            assert_eq!(epochs(&store, ID), vec![old_epoch + 2]);
            Ok(())
        })
        .unwrap();
    assert_eq!(epochs(&store, ID), vec![old_epoch + 2]);
    assert_eq!(store.count_dirty_chunks().unwrap(), 1);
    assert_eq!(store.sync_and_clear_dirty_chunks(|| Ok(())).unwrap(), 1);
    assert_eq!(store.count_dirty_chunks().unwrap(), 0);
}

#[test]
fn sync_failure_preserves_markers_and_does_not_reuse_epoch() {
    let dir = tempfile::tempdir().unwrap();
    let store = MetaStore::open(&store_config(&dir)).unwrap();
    mark(&store, ID);
    let old_epoch = epochs(&store, ID)[0];
    let err = store
        .sync_and_clear_dirty_chunks(|| {
            mark(&store, ID);
            Err(Error::IoError("injected sync failure".into()))
        })
        .unwrap_err();
    assert_eq!(err, Error::IoError("injected sync failure".into()));
    assert_eq!(epochs(&store, ID), vec![old_epoch, old_epoch + 1]);
    assert_eq!(
        store
            .sync_and_clear_dirty_chunks(|| {
                mark(&store, ID);
                Ok(())
            })
            .unwrap(),
        1
    );
    assert_eq!(epochs(&store, ID), vec![old_epoch + 2]);
}

#[test]
fn mixed_legacy_and_epoch_markers_deduplicate_across_cleanup_batches() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = store_config(&dir);
    let store = MetaStore::open(&config).unwrap();
    let mut batch = RocksDB::new_write_batch();
    let ids: BTreeSet<Vec<u8>> = (0..4300u32)
        .map(|index| [vec![0, 11, 20, 0xff], index.to_be_bytes().to_vec()].concat())
        .collect();
    for id in &ids {
        batch.put(MetaKey::dirty_chunk_key(id), []);
        batch.put(MetaKey::dirty_chunk_epoch_key(1, id), []);
        batch.put(MetaKey::dirty_chunk_epoch_key(256, id), []);
    }
    store.write(batch, true).unwrap();
    drop(store);
    config.rocksdb.create = false;
    let store = MetaStore::open(&config).unwrap();
    let actual: BTreeSet<Vec<u8>> = store
        .query_dirty_chunks()
        .unwrap()
        .into_iter()
        .map(|id| id.to_vec())
        .collect();
    assert_eq!(actual, ids);
    assert_eq!(store.count_dirty_chunks().unwrap(), ids.len() as u64);
    assert_eq!(
        store.sync_and_clear_dirty_chunks(|| Ok(())).unwrap(),
        ids.len() as u64
    );
    assert!(store.query_dirty_chunks().unwrap().is_empty());
    assert!(epoch_entries(&store).is_empty());
    assert_eq!(
        store
            .iterator()
            .iterate(MetaKey::dirty_chunk_key_prefix(), |_, _| Ok(()))
            .unwrap(),
        0
    );
}

#[test]
fn restart_advances_epoch_and_preserves_markers_until_dirty_recovery_succeeds() {
    for legacy in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let mut config = EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 2,
            use_direct_io_for_wal: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();
        engine.update(ID, &mut request(ORIGINAL)).unwrap();
        let old_epoch = epochs(&engine.meta_store, ID)[0];
        let replacement = vec![0x22; 9001];
        let pending = engine.update_chunk(ID, &mut request(&replacement)).unwrap();
        engine
            .persist_chunks(&[&pending], true, &mut Default::default())
            .unwrap();
        if legacy {
            let mut batch = RocksDB::new_write_batch();
            for (epoch, id) in epoch_entries(&engine.meta_store) {
                batch.delete(MetaKey::dirty_chunk_epoch_key(epoch, &id));
                batch.put(MetaKey::dirty_chunk_key(&id), []);
            }
            engine.meta_store.write(batch, true).unwrap();
        }
        pending.chunk.pwrite(&[0xff], 0, true).unwrap();
        let wal = raw_value(&engine.meta_store, &MetaKey::writing_chunk_key(ID));
        drop(pending);
        drop(engine);

        // No chunk references survive this simulated process restart.
        config.create = false;
        let engine = Engine::open(&config).unwrap();
        assert_eq!(engine.count_dirty_chunks().unwrap(), 1);
        let result = engine.check_dirty_chunks_on_load(true);
        if common::fiemap_unsupported(&result) {
            return;
        }
        assert!(
            matches!(result, Err(Error::ChecksumMismatch(_))),
            "{result:?}"
        );
        assert_eq!(engine.count_dirty_chunks().unwrap(), 1);
        assert_eq!(
            raw_value(&engine.meta_store, &MetaKey::writing_chunk_key(ID)),
            wal
        );
        {
            let list = engine.writing_list.get(b"p:".as_slice()).unwrap();
            list.get(ID)
                .unwrap()
                .chunk
                .pwrite(&replacement, 0, true)
                .unwrap();
        }
        // New markers created after reopening must have a distinct epoch.
        mark(&engine.meta_store, ID);
        if !legacy {
            assert!(epochs(&engine.meta_store, ID).last().unwrap() > &old_epoch);
        }
        engine.check_dirty_chunks_on_load(true).unwrap();
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);
        engine.handle_uncommitted_chunks(b"p:", 1).unwrap();
        assert_data(&engine.get(ID).unwrap().unwrap(), &replacement);
        assert!(raw_value(&engine.meta_store, &MetaKey::writing_chunk_key(ID)).is_none());
        assert_eq!(engine.sync_and_clear_dirty_chunks().unwrap(), 0);
    }
}

#[test]
fn exhausted_epoch_is_rejected_without_deleting_markers_or_wrapping() {
    let dir = tempfile::tempdir().unwrap();
    let mut config = store_config(&dir);
    let store = MetaStore::open(&config).unwrap();
    let mut batch = RocksDB::new_write_batch();
    batch.put(MetaKey::dirty_chunk_epoch_key(u64::MAX - 1, ID), []);
    store.write(batch, true).unwrap();
    drop(store);
    config.rocksdb.create = false;
    let store = MetaStore::open(&config).unwrap();
    mark(&store, ID);
    assert_eq!(epochs(&store, ID), vec![u64::MAX - 1, u64::MAX]);
    assert!(store.sync_and_clear_dirty_chunks(|| Ok(())).is_err());
    assert_eq!(epochs(&store, ID), vec![u64::MAX - 1, u64::MAX]);
    drop(store);
    assert!(MetaStore::open(&config).is_err());
}
