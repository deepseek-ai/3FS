mod common;

use chunk_engine::*;
use std::collections::BTreeMap;
use std::sync::atomic::Ordering;

const KIB: usize = 1024;

fn config(dir: &tempfile::TempDir, create: bool) -> EngineConfig {
    EngineConfig {
        path: dir.path().into(),
        create,
        prefix_len: 2,
        ..Default::default()
    }
}

fn request(data: &[u8], offset: usize, normal: bool) -> UpdateReq {
    UpdateReq {
        data: data.as_ptr() as _,
        length: data.len() as _,
        offset: offset as _,
        checksum: crc32c::crc32c(data),
        use_normal_fd: normal,
        disable_append_optimization: false,
        ..Default::default()
    }
}

fn data(len: usize, seed: usize) -> Vec<u8> {
    (0..len).map(|index| ((index + seed) % 251) as u8).collect()
}

fn assert_contents(chunk: &Chunk, expected: &[u8], normal: bool) {
    assert_eq!(chunk.meta().len as usize, expected.len());
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    assert_eq!(
        chunk.meta().fragment_checksums.as_slice(),
        expected
            .chunks(FRAGMENT_SIZE)
            .map(crc32c::crc32c)
            .collect::<Vec<_>>()
    );
    let mut actual = AlignedBuffer::new(expected.len().next_multiple_of(4096));
    chunk.pread(&mut actual, 0, normal).unwrap();
    assert_eq!(&actual[..expected.len()], expected);
}

fn positions(chunk: &Chunk) -> Vec<Position> {
    chunk.meta().positions().collect()
}

fn occupied(engine: &Engine) -> u64 {
    let usage = engine.used_size();
    (usage.allocated_size - usage.reserved_size).0
}

fn assert_index(engine: &Engine, pos: Position, id: Option<&[u8]>) {
    let key = MetaKey::pos_to_chunk_key(pos);
    let mut iterator = engine.meta_store.iterator();
    iterator.seek(&key).unwrap();
    if let Some(id) = id {
        assert_eq!(iterator.key(), Some(key.as_ref()));
        assert_eq!(iterator.value(), Some(id));
    } else {
        assert_ne!(iterator.key(), Some(key.as_ref()));
    }
}

fn pending_reader(engine: &Engine, id: &[u8]) -> ChunkArc {
    let mut chunks = BTreeMap::from([(id, (GetOption::default(), None))]);
    engine.batch_get(&mut chunks, true).unwrap();
    chunks.remove(id).unwrap().1.unwrap()
}

#[test]
fn append_grows_to_two_mebibytes_without_copying_existing_blocks() {
    for normal in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let id = b"a:growth";
        let mut expected = Vec::new();
        let mut previous_positions = Vec::new();
        let mut snapshots = Vec::new();
        for (step, length) in [64, 64, 128, 256, 512, 1024].into_iter().enumerate() {
            let appended = data(length * KIB, step * 17);
            let mut req = request(&appended, expected.len(), normal);
            let current = engine.update(id, &mut req).unwrap();
            expected.extend_from_slice(&appended);
            assert_eq!(req.copy_on_write_times, 0);
            assert_eq!(req.copy_on_write_read_times, 0);
            assert_eq!(req.pread_times, 0);
            assert_eq!(req.allocate_times, 1);
            let current_positions = positions(&current);
            assert_eq!(current_positions.len(), step + 1);
            assert_eq!(&current_positions[..step], previous_positions);
            assert_eq!(
                current_positions[step].chunk_size().0,
                (length * KIB) as u64
            );
            assert_eq!(current.capacity() as usize, expected.len());
            assert_eq!(occupied(&engine), expected.len() as u64);
            assert_eq!(
                engine.meta_store.query_used_size(b"a:").unwrap(),
                expected.len() as u64
            );
            for &pos in &current_positions {
                assert_index(&engine, pos, Some(id));
            }
            assert_contents(&current, &expected, normal);
            previous_positions = current_positions;
            snapshots.push((current, expected.len()));
        }
        for (snapshot, len) in &snapshots {
            assert_contents(snapshot, &expected[..*len], normal);
        }
        drop(snapshots);
        drop(engine);

        let engine = Engine::open(&config(&dir, false)).unwrap();
        let current = engine.get(id).unwrap().unwrap();
        assert_eq!(positions(&current), previous_positions);
        assert_contents(&current, &expected, normal);
        assert_eq!(occupied(&engine), expected.len() as u64);
        drop(current);
        drop(engine.remove(id).unwrap());
        assert_eq!(occupied(&engine), 0);
        assert_eq!(engine.meta_store.query_used_size(b"a:").unwrap(), 0);
        for pos in previous_positions {
            assert_index(&engine, pos, None);
        }
    }
}

#[test]
fn append_optimization_can_be_disabled_and_reenabled() {
    for normal in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let id = b"a:toggle";
        let mut expected = data(64 * KIB, 7);
        let mut req = request(&expected, 0, normal);
        // The extent-test helper explicitly enables append optimization.
        assert!(!req.disable_append_optimization);
        let first = engine.update(id, &mut req).unwrap();
        let mut snapshots = vec![(first, expected.len())];

        let appended = data(KIB, 19);
        let mut req = request(&appended, expected.len(), normal);
        let fragmented = engine.update(id, &mut req).unwrap();
        expected.extend_from_slice(&appended);
        let fragmented_positions = positions(&fragmented);
        assert_eq!(fragmented_positions.len(), 2);
        assert_eq!(fragmented.capacity(), (128 * KIB) as u32);
        assert_eq!(req.copy_on_write_times, 0);
        snapshots.push((fragmented, expected.len()));

        // Disabling the optimization preserves the existing layout while an
        // append fits in its capacity, including its shared partial fragment.
        let appended = data(32 * KIB, 43);
        let mut req = request(&appended, expected.len(), normal);
        req.disable_append_optimization = true;
        let within_capacity = engine.update(id, &mut req).unwrap();
        expected.extend_from_slice(&appended);
        assert_eq!(positions(&within_capacity), fragmented_positions);
        assert_eq!(req.copy_on_write_times, 0);
        assert_eq!(req.allocate_times, 0);
        snapshots.push((within_capacity, expected.len()));

        let appended = data(64 * KIB, 61);
        let mut req = request(&appended, expected.len(), normal);
        req.disable_append_optimization = true;
        let contiguous = engine.update(id, &mut req).unwrap();
        expected.extend_from_slice(&appended);
        let contiguous_positions = positions(&contiguous);
        assert_eq!(contiguous_positions.len(), 1);
        assert_eq!(contiguous.capacity(), (256 * KIB) as u32);
        assert_eq!(req.copy_on_write_times, 1);
        assert_eq!(req.allocate_times, 1);
        assert!(!fragmented_positions.contains(&contiguous_positions[0]));
        snapshots.push((contiguous, expected.len()));

        // Enabling again extends the contiguous replacement without copying it.
        let appended = data(128 * KIB, 89);
        let mut req = request(&appended, expected.len(), normal);
        let current = engine.update(id, &mut req).unwrap();
        expected.extend_from_slice(&appended);
        let current_positions = positions(&current);
        assert_eq!(current_positions.len(), 2);
        assert_eq!(current_positions[..1], contiguous_positions);
        assert_eq!(current.capacity(), (512 * KIB) as u32);
        assert_eq!(req.copy_on_write_times, 0);
        assert_eq!(req.allocate_times, 1);
        assert_contents(&current, &expected, normal);
        for (snapshot, len) in &snapshots {
            assert_contents(snapshot, &expected[..*len], normal);
        }
        for &pos in &fragmented_positions {
            assert_index(&engine, pos, None);
        }
        for &pos in &current_positions {
            assert_index(&engine, pos, Some(id));
        }
        assert_eq!(occupied(&engine), (640 * KIB) as u64);
        drop(snapshots);
        assert_eq!(occupied(&engine), (512 * KIB) as u64);
        drop(current);
        drop(engine);

        let engine = Engine::open(&config(&dir, false)).unwrap();
        let current = engine.get(id).unwrap().unwrap();
        assert_eq!(positions(&current), current_positions);
        assert_contents(&current, &expected, normal);
        assert_eq!(occupied(&engine), (512 * KIB) as u64);
        assert_eq!(
            engine.meta_store.query_used_size(b"a:").unwrap(),
            (512 * KIB) as u64
        );
        drop(current);
        drop(engine.remove(id).unwrap());
        assert_eq!(occupied(&engine), 0);
    }
}

#[test]
fn unaligned_append_gap_and_reads_cross_multiple_blocks() {
    for normal in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let id = b"a:unaligned";
        let mut expected = data(64 * KIB - 13, 4);
        let first = engine
            .update(id, &mut request(&expected, 0, normal))
            .unwrap();
        let initial_len = expected.len();
        let appended = data(2 * 64 * KIB + 29, 19);
        let mut req = request(&appended, expected.len(), normal);
        let second = engine.update(id, &mut req).unwrap();
        expected.extend_from_slice(&appended);
        assert_eq!(req.copy_on_write_times, 0);
        assert_eq!(positions(&second).len(), 3);
        assert_eq!(first.meta().pos, second.meta().pos);
        assert_contents(&second, &expected, normal);

        let appended = data(71, 83);
        let offset = 512 * KIB + 7;
        let mut req = request(&appended, offset, normal);
        let third = engine.update(id, &mut req).unwrap();
        expected.resize(offset, 0);
        expected.extend_from_slice(&appended);
        assert_eq!(req.copy_on_write_times, 0);
        assert_eq!(positions(&third).len(), 5);
        assert_contents(&third, &expected, normal);
        assert_contents(&first, &expected[..initial_len], normal);
        assert_contents(&second, &expected[..second.meta().len as usize], normal);

        // Aligned partial reads exercise both a boundary crossing and a start
        // inside a later physical block, using the same logical byte offsets.
        for (offset, len) in [
            (60 * KIB, 12 * KIB),
            (124 * KIB, 16 * KIB),
            (260 * KIB, 8 * KIB),
        ] {
            let mut actual = AlignedBuffer::new(len);
            third.pread(&mut actual, offset as _, normal).unwrap();
            assert_eq!(&actual[..], &expected[offset..offset + len]);
        }
    }
}

#[test]
fn move_from_a_tail_block_consolidates_and_keeps_old_readers_alive() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:move";
    let mut expected = data(64 * KIB, 1);
    drop(engine.update(id, &mut request(&expected, 0, true)).unwrap());
    let appended = data(64 * KIB + 17, 9);
    let original = engine
        .update(id, &mut request(&appended, expected.len(), true))
        .unwrap();
    expected.extend_from_slice(&appended);
    let old_positions = positions(&original);
    assert_eq!(old_positions.len(), 3);

    let moved = engine
        .move_chunk(id, Some(old_positions[2]))
        .unwrap()
        .unwrap();
    assert_eq!(positions(&moved).len(), 1);
    assert_eq!(moved.capacity(), original.capacity());
    assert!(!old_positions.contains(&moved.meta().pos));
    assert_eq!(
        engine.meta_store.query_used_size(b"a:").unwrap(),
        moved.capacity() as u64
    );
    assert_eq!(occupied(&engine), 2 * moved.capacity() as u64);
    assert_contents(&original, &expected, true);
    assert_contents(&moved, &expected, true);
    for &pos in &old_positions {
        assert_index(&engine, pos, None);
        assert!(engine.move_chunk(id, Some(pos)).unwrap().is_none());
    }
    assert_index(&engine, moved.meta().pos, Some(id));
    drop(original);
    assert_eq!(occupied(&engine), moved.capacity() as u64);
}

#[test]
fn overwrite_and_shrinking_truncate_preserve_fragmented_snapshots() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:snapshot";
    let mut expected = data(64 * KIB, 3);
    drop(engine.update(id, &mut request(&expected, 0, true)).unwrap());
    let appended = data(130 * KIB, 71);
    let original = engine
        .update(id, &mut request(&appended, expected.len(), true))
        .unwrap();
    expected.extend_from_slice(&appended);
    let original_data = expected.clone();
    let replacement = data(3 * KIB, 211);
    let offset = 64 * KIB - 13;
    let mut req = request(&replacement, offset, true);
    let overwritten = engine.update(id, &mut req).unwrap();
    expected[offset..offset + replacement.len()].copy_from_slice(&replacement);
    assert_eq!(req.copy_on_write_times, 1);
    assert_eq!(positions(&overwritten).len(), 1);
    assert_contents(&overwritten, &expected, true);
    assert_contents(&original, &original_data, true);

    let shortened_len = 64 * KIB + 7;
    let shortened = engine.truncate(id, shortened_len as _).unwrap();
    assert_eq!(positions(&shortened).len(), 1);
    assert_ne!(shortened.meta().pos, overwritten.meta().pos);
    let tail = data(2 * 64 * KIB, 97);
    let appended = engine
        .update(id, &mut request(&tail, shortened_len, true))
        .unwrap();
    let mut newest = expected[..shortened_len].to_vec();
    newest.extend_from_slice(&tail);
    assert_contents(&appended, &newest, true);
    assert_contents(&overwritten, &expected, true);
    assert_contents(&original, &original_data, true);
    drop(engine.remove(id).unwrap());
    assert_eq!(engine.meta_store.query_used_size(b"a:").unwrap(), 0);
    assert_contents(&appended, &newest, true);
    drop((original, overwritten, shortened, appended));
    assert_eq!(occupied(&engine), 0);
}

#[test]
fn failed_and_abandoned_append_release_only_new_blocks() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:failure";
    let original = data(64 * KIB - 19, 7);
    drop(engine.update(id, &mut request(&original, 0, true)).unwrap());
    let before = occupied(&engine);
    let old_meta = engine.meta_store.get_chunk_meta(id).unwrap();
    let appended = data(100 * KIB, 23);

    // The first extension can use the existing 64 KiB group, while the next
    // size class has no group. A partial reservation must unwind completely.
    engine.allow_to_allocate.store(false, Ordering::Release);
    let mut req = request(&appended, original.len(), true);
    assert!(matches!(engine.update(id, &mut req), Err(Error::NoSpace)));
    assert_eq!(occupied(&engine), before);
    assert_eq!(engine.meta_store.get_chunk_meta(id).unwrap(), old_meta);
    assert_contents(&engine.get(id).unwrap().unwrap(), &original, true);
    engine.allow_to_allocate.store(true, Ordering::Release);

    let mut req = request(&appended, original.len(), true);
    req.checksum ^= 1;
    assert!(matches!(
        engine.update(id, &mut req),
        Err(Error::ChecksumMismatch(_))
    ));
    assert_eq!(occupied(&engine), before);
    assert_eq!(engine.meta_store.get_chunk_meta(id).unwrap(), old_meta);

    let pending = engine
        .update_chunk(id, &mut request(&appended, original.len(), true))
        .unwrap();
    assert!(positions(&pending.chunk).len() > 1);
    let mut combined = original.clone();
    combined.extend_from_slice(&appended);
    assert_contents(&pending.chunk, &combined, true);
    drop(pending);
    assert_eq!(occupied(&engine), before);
    assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
    assert_eq!(engine.meta_store.get_chunk_meta(id).unwrap(), old_meta);
    assert_contents(&engine.get(id).unwrap().unwrap(), &original, true);

    let retry = data(appended.len(), 133);
    combined.truncate(original.len());
    combined.extend_from_slice(&retry);
    let current = engine
        .update(id, &mut request(&retry, original.len(), true))
        .unwrap();
    assert_contents(&current, &combined, true);
}

#[test]
fn aborted_replacement_preserves_the_persisted_append_through_recovery() {
    check_aborted_replacement(32 * KIB, &[KIB, 48 * KIB], false, true);
}

#[test]
fn aborted_in_capacity_replacement_preserves_pending_with_append_optimization_disabled() {
    for normal in [false, true] {
        check_aborted_replacement(2 * KIB, &[3 * KIB], true, normal);
    }
}

fn check_aborted_replacement(
    appended_len: usize,
    replacement_lengths: &[usize],
    disable_append_optimization: bool,
    normal: bool,
) {
    let dir = tempfile::tempdir().unwrap();
    let mut config = config(&dir, true);
    config.use_direct_io_for_wal = true;
    let id = b"a:replacement";
    let original = data(60 * KIB - 1, 17);
    let appended = data(appended_len, 37);
    let expected = [original.as_slice(), &appended].concat();
    let request = |bytes: &[u8], offset| UpdateReq {
        disable_append_optimization,
        ..request(bytes, offset, normal)
    };
    {
        let engine = Engine::open(&config).unwrap();
        let committed = engine.update(id, &mut request(&original, 0)).unwrap();
        assert_eq!(committed.capacity() as usize, 64 * KIB);
        let pending = engine
            .update_chunk(id, &mut request(&appended, original.len()))
            .unwrap();
        assert_eq!(pending.meta().pos, committed.meta().pos);
        if disable_append_optimization {
            assert_eq!(positions(&pending.chunk), vec![committed.meta().pos]);
        } else {
            assert_eq!(positions(&pending.chunk).len(), 2);
        }
        engine
            .persist_chunks(&[&pending], true, &mut Default::default())
            .unwrap();
        drop(pending);

        // A replacement may fit in the old tail or grow past it. Neither may
        // disturb the WAL version if its batch is abandoned before persist.
        let pending = pending_reader(&engine, id);
        for &length in replacement_lengths {
            let replacement = data(length, 123);
            let prepared = engine
                .update_chunk(id, &mut request(&replacement, original.len()))
                .unwrap();
            if disable_append_optimization {
                assert!(original.len() + length <= committed.capacity() as usize);
                assert_ne!(prepared.meta().pos, pending.meta().pos);
            }
            assert_contents(
                &prepared.chunk,
                &[original.as_slice(), &replacement].concat(),
                normal,
            );
            assert_contents(&pending, &expected, normal);
            drop(prepared);
        }
        if disable_append_optimization {
            // Extending also writes into the shared tail, this time with zeros.
            let mut extended = original.clone();
            extended.resize(original.len() + KIB, 0);
            let mut req = UpdateReq {
                is_truncate: true,
                is_extend: true,
                ..request(&[], extended.len())
            };
            let prepared = engine.update_chunk(id, &mut req).unwrap();
            assert_contents(&prepared.chunk, &extended, normal);
            assert_contents(&pending, &expected, normal);
        }
        assert_contents(&committed, &original, normal);
    }

    config.create = false;
    let engine = Engine::open(&config).unwrap();
    let result = engine.check_dirty_chunks_on_load(false);
    if common::fiemap_unsupported(&result) {
        return;
    }
    result.unwrap();
    assert_contents(&engine.get(id).unwrap().unwrap(), &original, normal);
    assert_contents(&pending_reader(&engine, id), &expected, normal);
    engine.handle_uncommitted_chunks(b"a:", 1).unwrap();
    assert_contents(&engine.get(id).unwrap().unwrap(), &expected, normal);
}

#[test]
fn recovered_append_commits_or_discards_new_blocks_without_releasing_shared_blocks() {
    for discard in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let id = b"a:recovery";
        let mut original = data(64 * KIB, 41);
        let second = data(19, 53);
        let appended = data(240 * KIB, 67);
        let (committed_positions, pending_positions) = {
            let engine = Engine::open(&config(&dir, true)).unwrap();
            drop(engine.update(id, &mut request(&original, 0, true)).unwrap());
            let committed = engine
                .update(id, &mut request(&second, original.len(), true))
                .unwrap();
            original.extend_from_slice(&second);
            let pending = engine
                .update_chunk(id, &mut request(&appended, original.len(), true))
                .unwrap();
            let committed_positions = positions(&committed);
            let pending_positions = positions(&pending.chunk);
            assert_eq!(committed_positions.len(), 2);
            assert_eq!(pending_positions.len(), 4);
            assert_eq!(&pending_positions[..2], committed_positions);
            engine
                .persist_chunks(&[&pending], true, &mut Default::default())
                .unwrap();
            (committed_positions, pending_positions)
        };
        let mut combined = original.clone();
        combined.extend_from_slice(&appended);
        let engine = Engine::open(&config(&dir, false)).unwrap();
        assert_eq!(occupied(&engine), (512 * KIB) as u64);
        assert_eq!(
            engine.meta_store.query_used_size(b"a:").unwrap(),
            (128 * KIB) as u64
        );
        let committed = engine.get(id).unwrap().unwrap();
        let pending = pending_reader(&engine, id);
        assert_eq!(positions(&committed), committed_positions);
        assert_eq!(positions(&pending), pending_positions);
        assert_contents(&committed, &original, true);
        assert_contents(&pending, &combined, true);
        if discard {
            engine.discard_uncommitted_chunks(b"a:").unwrap();
            // The pending reader owns its additional blocks until released.
            assert_eq!(occupied(&engine), (512 * KIB) as u64);
            assert_contents(&pending, &combined, true);
            drop(pending);
            assert_eq!(occupied(&engine), (128 * KIB) as u64);
        } else {
            engine.handle_uncommitted_chunks(b"a:", 9).unwrap();
            assert_contents(&engine.get(id).unwrap().unwrap(), &combined, true);
            assert_contents(&committed, &original, true);
            assert_eq!(
                engine.meta_store.query_used_size(b"a:").unwrap(),
                (512 * KIB) as u64
            );
            drop(pending);
        }
        assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
        drop(committed);
        drop(engine);

        let engine = Engine::open(&config(&dir, false)).unwrap();
        let current = engine.get(id).unwrap().unwrap();
        assert_contents(&current, if discard { &original } else { &combined }, true);
        let expected_positions = if discard {
            &committed_positions
        } else {
            &pending_positions
        };
        assert_eq!(&positions(&current), expected_positions);
        for &pos in expected_positions {
            assert_index(&engine, pos, Some(id));
        }
        for &pos in &pending_positions[committed_positions.len()..] {
            if discard {
                assert_index(&engine, pos, None);
            }
        }
        drop(current);
        drop(
            engine
                .update(
                    id,
                    &mut UpdateReq {
                        is_remove: true,
                        chain_ver: if discard { 0 } else { 9 },
                        ..Default::default()
                    },
                )
                .unwrap(),
        );
        assert_eq!(occupied(&engine), 0);
    }
}

#[test]
fn explicit_exact_size_appends_keep_the_contiguous_allocation_contract() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:exact";
    let original = data(100 * KIB, 17);
    let mut req = request(&original, 0, true);
    req.exact_chunk_size = true;
    let first = engine.update(id, &mut req).unwrap();
    assert_eq!(first.capacity(), (100 * KIB) as u32);
    let appended = data(4 * KIB, 73);
    let mut req = request(&appended, original.len(), true);
    req.exact_chunk_size = true;
    let second = engine.update(id, &mut req).unwrap();
    assert_eq!(req.copy_on_write_times, 1);
    assert_eq!(positions(&second).len(), 1);
    assert_eq!(second.capacity(), (104 * KIB) as u32);
    assert_ne!(first.meta().pos, second.meta().pos);
    assert_contents(&second, &[original.as_slice(), &appended].concat(), true);
    assert_contents(&first, &original, true);
}

#[test]
fn batch_commit_and_prefix_remove_account_for_all_blocks() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let ids: [&[u8]; 2] = [b"a:batch_one", b"a:batch_two"];
    let original = data(64 * KIB, 11);
    let appended = data(80 * KIB, 53);
    for id in ids {
        drop(engine.update(id, &mut request(&original, 0, true)).unwrap());
    }
    let writes: Vec<_> = ids
        .iter()
        .map(|id| {
            engine
                .update_chunk(id, &mut request(&appended, original.len(), true))
                .unwrap()
        })
        .collect();
    engine
        .persist_chunks(
            &writes.iter().collect::<Vec<_>>(),
            true,
            &mut Default::default(),
        )
        .unwrap();
    engine
        .commit_chunks(writes, true, &mut Default::default())
        .unwrap();
    let readers: Vec<_> = ids
        .iter()
        .map(|id| engine.get(id).unwrap().unwrap())
        .collect();
    for reader in &readers {
        assert_eq!(positions(reader).len(), 3);
        assert_contents(reader, &[original.as_slice(), &appended].concat(), true);
    }
    assert_eq!(
        engine.meta_store.query_used_size(b"a:").unwrap(),
        (512 * KIB) as u64
    );
    assert_eq!(engine.batch_remove(b"a:", u64::MAX).unwrap(), 2);
    assert_eq!(engine.meta_store.query_used_size(b"a:").unwrap(), 0);
    assert_eq!(occupied(&engine), (512 * KIB) as u64);
    for reader in &readers {
        for pos in positions(reader) {
            assert_index(&engine, pos, None);
        }
        assert_contents(reader, &[original.as_slice(), &appended].concat(), true);
    }
    drop(readers);
    assert_eq!(occupied(&engine), 0);
}

#[test]
fn pending_fragmented_append_survives_relocation_and_restart() {
    for persist_before_move in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let id = b"a:pending_move";
        let original = data(64 * KIB, 71);
        let appended = data(70 * KIB, 113);
        let pending_positions = {
            let engine = Engine::open(&config(&dir, true)).unwrap();
            drop(engine.update(id, &mut request(&original, 0, true)).unwrap());
            let pending = engine
                .update_chunk(id, &mut request(&appended, original.len(), true))
                .unwrap();
            let pending_positions = positions(&pending.chunk);
            if persist_before_move {
                engine
                    .persist_chunks(&[&pending], true, &mut Default::default())
                    .unwrap();
            }
            let moved = engine
                .move_chunk(id, Some(pending.meta().pos))
                .unwrap()
                .unwrap();
            assert!(!pending_positions.contains(&moved.meta().pos));
            if !persist_before_move {
                engine
                    .persist_chunks(&[&pending], true, &mut Default::default())
                    .unwrap();
            }
            assert_contents(&moved, &original, true);
            pending_positions
        };

        let engine = Engine::open(&config(&dir, false)).unwrap();
        assert_eq!(engine.query_uncommitted_chunks(b"a:").unwrap().len(), 1);
        assert_eq!(occupied(&engine), (320 * KIB) as u64);
        let committed = engine.get(id).unwrap().unwrap();
        assert_contents(&committed, &original, true);
        let pending = pending_reader(&engine, id);
        assert_eq!(positions(&pending), pending_positions);
        let combined = [original.as_slice(), &appended].concat();
        assert_contents(&pending, &combined, true);
        engine.handle_uncommitted_chunks(b"a:", 7).unwrap();
        assert_contents(&engine.get(id).unwrap().unwrap(), &combined, true);
        assert_contents(&committed, &original, true);
        assert_eq!(
            engine.meta_store.query_used_size(b"a:").unwrap(),
            (256 * KIB) as u64
        );
        drop(committed);
        assert_eq!(occupied(&engine), (256 * KIB) as u64);
        for pos in pending_positions {
            assert_index(&engine, pos, Some(id));
        }
    }
}

#[test]
fn cow_reports_corruption_in_a_later_extent_without_committing_a_replacement() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:corruption";
    let original = data(64 * KIB, 23);
    drop(engine.update(id, &mut request(&original, 0, true)).unwrap());
    let appended = data(80 * KIB, 91);
    let current = engine
        .update(id, &mut request(&appended, original.len(), true))
        .unwrap();
    let saved_meta = current.meta().clone();
    let saved_occupied = occupied(&engine);
    current
        .pwrite(&[0xff; 4096], 128 * KIB as u32, true)
        .unwrap();
    let replacement = data(4096, 19);
    let mut req = request(&replacement, 0, true);
    assert!(matches!(
        engine.update(id, &mut req),
        Err(Error::ChecksumMismatch(_))
    ));
    assert_eq!(
        req.out_checksum_mismatch_source,
        ChecksumMismatchSource::StoredDataRead as u8
    );
    assert_eq!(
        engine.meta_store.get_chunk_meta(id).unwrap(),
        Some(saved_meta)
    );
    assert_eq!(occupied(&engine), saved_occupied);
    assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
}

#[test]
fn append_does_not_use_a_larger_fallback_slot_when_its_size_class_is_exhausted() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:full_class";
    let original = data(64 * KIB, 31);
    let current = engine.update(id, &mut request(&original, 0, true)).unwrap();
    let old_meta = current.meta().clone();
    let allocator = engine.allocators.select_by_pos(current.meta().pos).unwrap();
    let held: Vec<_> = (0..255)
        .map(|index| {
            allocator
                .allocate(
                    ChunkOwner::from_chunk_id(format!("b:held/{index}").as_bytes()),
                    false,
                )
                .unwrap()
        })
        .collect();
    // Normal initial allocation may use this fallback pool. Extending a chunk
    // must keep its geometric layout so subsequent appends remain free of CoW.
    drop(
        engine
            .allocators
            .allocate(
                ChunkOwner::from_chunk_id(b"b:fallback"),
                CHUNK_SIZE_NORMAL,
                true,
            )
            .unwrap(),
    );
    engine.allow_to_allocate.store(false, Ordering::Release);
    let before = occupied(&engine);
    let appended = [0x17];
    assert!(matches!(
        engine.update(id, &mut request(&appended, original.len(), true)),
        Err(Error::NoSpace)
    ));
    assert_eq!(occupied(&engine), before);
    assert_eq!(
        engine.meta_store.get_chunk_meta(id).unwrap(),
        Some(old_meta)
    );
    assert_contents(&current, &original, true);

    engine.allow_to_allocate.store(true, Ordering::Release);
    let mut req = request(&appended, original.len(), true);
    let grown = engine.update(id, &mut req).unwrap();
    assert_eq!(req.copy_on_write_times, 0);
    assert_eq!(grown.capacity(), (128 * KIB) as u32);
    assert_eq!(positions(&grown).len(), 2);
    assert_eq!(positions(&grown)[1].chunk_size(), CHUNK_SIZE_SMALL);
    assert_contents(&grown, &[original.as_slice(), &appended].concat(), true);
    drop(held);
}

#[test]
fn oversized_append_and_overflow_are_rejected_without_changing_any_block() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:bounds";
    let original = data(64 * KIB, 11);
    let current = engine.update(id, &mut request(&original, 0, true)).unwrap();
    let old_meta = current.meta().clone();
    let before = occupied(&engine);
    for offset in [CHUNK_SIZE_ULTRA.0 as usize, u32::MAX as usize] {
        let mut req = request(&[0x29], offset, true);
        assert!(matches!(
            engine.update(id, &mut req),
            Err(Error::InvalidArg(_))
        ));
        assert_eq!(occupied(&engine), before);
        assert_eq!(
            engine.meta_store.get_chunk_meta(id).unwrap(),
            Some(old_meta.clone())
        );
        assert_contents(&current, &original, true);
    }
    assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
}

#[test]
fn aligned_vectored_append_splits_gap_payload_and_zero_tail_across_blocks() {
    for normal in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let id = b"a:vectored";
        let mut original = AlignedBuffer::new(32 * KIB);
        original.fill(0x17);
        let initial = engine
            .update(id, &mut request(&original, 0, normal))
            .unwrap();
        let mut appended = AlignedBuffer::new(200 * KIB);
        for (index, byte) in appended.iter_mut().enumerate() {
            *byte = (index % 239) as u8;
        }
        let offset = 96 * KIB;
        let mut req = request(&appended, offset, normal);
        let current = engine.update(id, &mut req).unwrap();
        assert_eq!(req.copy_on_write_times, 0);
        assert_eq!(req.pread_times, 0);
        assert_eq!(req.safe_write_direct_append, 1);
        assert_eq!(req.safe_write_truncate_extend, 1);
        assert_eq!(req.safe_write_indirect_append, 0);
        assert_eq!(req.pwrite_times, 4);
        assert_eq!(current.capacity(), (512 * KIB) as u32);
        assert_eq!(positions(&current).len(), 4);
        let mut expected = original.to_vec();
        expected.resize(offset, 0);
        expected.extend_from_slice(&appended);
        assert_contents(&current, &expected, normal);
        assert_contents(&initial, &original, normal);
        let mut full_capacity = AlignedBuffer::new(current.capacity() as usize);
        current.pread(&mut full_capacity, 0, normal).unwrap();
        assert!(full_capacity[expected.len()..]
            .iter()
            .all(|&byte| byte == 0));
    }
}
