mod common;

use chunk_engine::*;
use std::collections::BTreeMap;
use std::sync::atomic::Ordering;

const BLOCK: usize = FRAGMENT_SIZE;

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
        use_64kib_extents: true,
        ..Default::default()
    }
}

fn payload(len: usize, seed: usize) -> Vec<u8> {
    (0..len).map(|index| ((index + seed) % 251) as u8).collect()
}

fn assert_content(chunk: &Chunk, expected: &[u8], normal: bool) {
    assert_eq!(chunk.meta().len as usize, expected.len());
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    assert_eq!(
        chunk.meta().fragment_checksums.as_slice(),
        expected
            .chunks(BLOCK)
            .map(crc32c::crc32c)
            .collect::<Vec<_>>()
    );
    if !expected.is_empty() {
        let mut actual = AlignedBuffer::new(expected.len().next_multiple_of(4096));
        chunk.pread(&mut actual, 0, normal).unwrap();
        assert_eq!(&actual[..expected.len()], expected);
    }
}

fn positions(chunk: &Chunk) -> Vec<Position> {
    chunk.meta().positions().collect()
}

fn assert_fixed_layout(chunk: &Chunk, count: usize) -> Vec<Position> {
    let positions = positions(chunk);
    assert_eq!(positions.len(), count);
    assert!(positions
        .iter()
        .all(|pos| pos.chunk_size() == CHUNK_SIZE_SMALL));
    positions
}

#[test]
fn overwrites_replace_only_touched_fragments_and_appends_allocate_only_new_extents() {
    for normal in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let id = b"a:fixed";
        let original_count = 20;
        let original = payload((original_count - 1) * BLOCK + 1025, 17);
        let first = engine
            .update(id, &mut request(&original, 0, normal))
            .unwrap();
        let original_positions = assert_fixed_layout(&first, original_count);

        let replacement = payload(15, 97);
        let offset = 2 * BLOCK - 7;
        let mut req = request(&replacement, offset, normal);
        let overwritten = engine.update(id, &mut req).unwrap();
        let updated_positions = assert_fixed_layout(&overwritten, original_count);
        assert_eq!(updated_positions[0], original_positions[0]);
        assert_ne!(updated_positions[1], original_positions[1]);
        assert_ne!(updated_positions[2], original_positions[2]);
        assert_eq!(updated_positions[3..], original_positions[3..]);
        let mut keys = engine.meta_store.iterator();
        for pos in [
            original_positions[0],
            updated_positions[1],
            updated_positions[2],
        ] {
            let key = MetaKey::pos_to_chunk_key(pos);
            keys.seek(&key).unwrap();
            assert_eq!(keys.key(), Some(key.as_ref()));
            assert_eq!(keys.value(), Some(id.as_slice()));
        }
        for &pos in &original_positions[1..3] {
            let key = MetaKey::pos_to_chunk_key(pos);
            keys.seek(&key).unwrap();
            assert_ne!(keys.key(), Some(key.as_ref()));
        }
        assert_eq!(req.allocate_times, 2);
        assert_eq!(req.pwrite_times, 2);
        assert_eq!(req.copy_on_write_read_bytes, (2 * BLOCK) as u64);
        let mut expected = original.clone();
        expected[offset..offset + replacement.len()].copy_from_slice(&replacement);
        assert_content(&overwritten, &expected, normal);
        assert_content(&first, &original, normal);

        // A fragment covered in full can be replaced without reading its old bytes.
        let replacement = payload(BLOCK, 109);
        let mut req = request(&replacement, BLOCK, normal);
        let replaced = engine.update(id, &mut req).unwrap();
        let replaced_positions = assert_fixed_layout(&replaced, original_count);
        assert_ne!(replaced_positions[1], updated_positions[1]);
        assert_eq!(replaced_positions[2..], updated_positions[2..]);
        assert_eq!(req.pread_times, 0);
        assert_eq!(req.pwrite_times, 1);
        expected[BLOCK..2 * BLOCK].copy_from_slice(&replacement);

        let appended = payload(2 * BLOCK + 11, 211);
        let mut req = request(&appended, expected.len() + 27, normal);
        let grown = engine.update(id, &mut req).unwrap();
        let grown_count = original_count + 2;
        assert_eq!(
            assert_fixed_layout(&grown, grown_count)[..original_count],
            replaced_positions
        );
        assert_eq!(req.allocate_times, 2);
        assert_eq!(req.copy_on_write_times, 0);
        let before_append = expected.clone();
        expected.resize(req.offset as usize, 0);
        expected.extend_from_slice(&appended);
        assert_content(&replaced, &before_append, normal);
        assert_content(&grown, &expected, normal);
        assert_eq!(
            engine.meta_store.query_used_size(b"a:").unwrap(),
            (grown_count * BLOCK) as u64
        );
    }
}

#[test]
fn a_legacy_slot_survives_append_and_converts_on_overwrite() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:legacy";
    let original = payload(2 * BLOCK - 31, 19);
    let mut legacy_req = request(&original, 0, true);
    legacy_req.use_64kib_extents = false;
    let legacy = engine.update(id, &mut legacy_req).unwrap();
    let legacy_pos = positions(&legacy);
    assert_eq!(legacy_pos.len(), 1);
    assert_eq!(legacy.capacity() as usize, 2 * BLOCK);

    let appended = payload(BLOCK + 53, 73);
    let mut req = UpdateReq {
        disable_append_optimization: true,
        ..request(&appended, original.len(), true)
    };
    let grown = engine.update(id, &mut req).unwrap();
    let grown_pos = positions(&grown);
    assert_eq!(grown_pos[0], legacy_pos[0]);
    assert_eq!(grown_pos.len(), 3);
    assert!(grown_pos[1..]
        .iter()
        .all(|pos| pos.chunk_size() == CHUNK_SIZE_SMALL));
    let before_overwrite = [original.as_slice(), &appended].concat();

    let replacement = b"changed";
    let mut req = request(replacement, BLOCK + 3, true);
    let converted = engine.update(id, &mut req).unwrap();
    let converted_pos = assert_fixed_layout(&converted, 4);
    assert_eq!(converted_pos[2..], grown_pos[1..]);
    let mut expected = before_overwrite.clone();
    expected[BLOCK + 3..][..replacement.len()].copy_from_slice(replacement);
    assert_content(&converted, &expected, true);
    assert_content(&grown, &before_overwrite, true);
    assert_content(&legacy, &original, true);

    let put_data = payload(2 * BLOCK + 9, 179);
    let mut put = UpdateReq {
        exact_chunk_size: true,
        is_put: true,
        ..request(&put_data, 0, true)
    };
    let overwritten = engine.update(id, &mut put).unwrap();
    assert_eq!(positions(&overwritten).len(), 1);
    assert_eq!(overwritten.capacity() as usize, 2 * BLOCK + 4096);
    assert_eq!(put.pread_times, 0);
    assert_content(&overwritten, &put_data, true);
    assert_content(&converted, &expected, true);
}

#[test]
fn overwrite_converts_unaligned_exact_size_boundaries() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:exact";
    let original = payload(BLOCK + 7, 23);
    let mut req = UpdateReq {
        exact_chunk_size: true,
        ..request(&original, 0, false)
    };
    let initial = engine.update(id, &mut req).unwrap();
    let initial_pos = positions(&initial);
    assert_eq!(initial_pos.len(), 1);
    assert_eq!(initial.capacity() as usize, BLOCK + 4096);

    let appended = payload(BLOCK, 83);
    let grown = engine
        .update(id, &mut request(&appended, original.len(), false))
        .unwrap();
    let grown_pos = positions(&grown);
    assert_eq!(grown_pos.len(), 2);
    assert_eq!(grown_pos[0], initial_pos[0]);
    assert_eq!(grown_pos[1].chunk_size(), CHUNK_SIZE_SMALL);

    let middle = b"replacement spans the old position boundary";
    let offset = initial.capacity() as usize - 5;
    let current = engine
        .update(id, &mut request(middle, offset, false))
        .unwrap();
    let current_pos = assert_fixed_layout(&current, 3);
    assert!(current_pos.iter().all(|pos| !grown_pos.contains(pos)));
    let before = [original.as_slice(), &appended].concat();
    let mut expected = before.clone();
    expected[offset..offset + middle.len()].copy_from_slice(middle);
    assert_content(&current, &expected, false);
    assert_content(&grown, &before, false);
    assert_content(&initial, &original, false);
}

#[test]
fn exact_chunk_size_takes_precedence_on_overwrite_and_append_growth() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:exact-rewrite";
    let original = payload(BLOCK + 7, 31);
    let fixed = engine.update(id, &mut request(&original, 0, true)).unwrap();
    assert_fixed_layout(&fixed, 2);

    let replacement = b"exact";
    let offset = BLOCK - 2;
    let mut req = UpdateReq {
        exact_chunk_size: true,
        ..request(replacement, offset, true)
    };
    let contiguous = engine.update(id, &mut req).unwrap();
    assert_eq!(positions(&contiguous).len(), 1);
    assert_eq!(contiguous.capacity() as usize, BLOCK + 4096);
    let mut expected = original.clone();
    expected[offset..][..replacement.len()].copy_from_slice(replacement);
    assert_content(&contiguous, &expected, true);

    let appended = payload(4096, 61);
    let mut req = UpdateReq {
        exact_chunk_size: true,
        ..request(&appended, expected.len(), true)
    };
    let grown = engine.update(id, &mut req).unwrap();
    assert_eq!(positions(&grown).len(), 1);
    assert_eq!(grown.capacity() as usize, BLOCK + 8192);
    assert_ne!(grown.meta().pos, contiguous.meta().pos);
    assert_eq!(req.copy_on_write_times, 1);
    assert_content(&grown, &[expected.as_slice(), &appended].concat(), true);
    assert_content(&contiguous, &expected, true);
    assert_content(&fixed, &original, true);
}

#[test]
fn overwrite_rebuilds_missing_legacy_fragment_checksums() {
    let dir = tempfile::tempdir().unwrap();
    let id = b"a:missing-checksums";
    let original = payload(2 * BLOCK + 59, 29);
    {
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let mut req = request(&original, 0, false);
        req.use_64kib_extents = false;
        let initial = engine.update(id, &mut req).unwrap();
        let mut legacy_meta = initial.meta().clone();
        legacy_meta.fragment_checksums.clear();
        // Change only the metadata record. Its physical layout stays committed.
        engine
            .meta_store
            .move_chunk(id, initial.meta(), &legacy_meta, true)
            .unwrap();
    }

    let engine = Engine::open(&config(&dir, false)).unwrap();
    let legacy = engine.get(id).unwrap().unwrap();
    assert_eq!(positions(&legacy).len(), 1);
    assert!(legacy.meta().fragment_checksums.is_empty());
    let replacement = b"new data";
    let offset = BLOCK + 17;
    let mut req = request(replacement, offset, false);
    let converted = engine.update(id, &mut req).unwrap();
    assert_fixed_layout(&converted, 3);
    assert_eq!(
        req.copy_on_write_read_bytes,
        original.len().next_multiple_of(4096) as u64
    );
    let mut expected = original.clone();
    expected[offset..offset + replacement.len()].copy_from_slice(replacement);
    assert_content(&converted, &expected, false);
    let mut actual = AlignedBuffer::new(original.len());
    legacy.pread(&mut actual, 0, false).unwrap();
    assert_eq!(&actual[..original.len()], original);
}

#[test]
fn shrinking_keeps_complete_extents_and_isolates_the_new_tail() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:truncate";
    let original = payload(4 * BLOCK, 31);
    let initial = engine.update(id, &mut request(&original, 0, true)).unwrap();
    let original_positions = assert_fixed_layout(&initial, 4);

    let mut aligned = UpdateReq {
        is_truncate: true,
        ..request(&[], 3 * BLOCK, true)
    };
    let shortened = engine.update(id, &mut aligned).unwrap();
    assert_eq!(assert_fixed_layout(&shortened, 3), original_positions[..3]);
    assert_eq!(aligned.allocate_times, 0);
    assert_eq!(aligned.pread_times, 0);
    assert_eq!(aligned.pwrite_times, 0);

    let new_len = BLOCK + 13;
    let mut partial = UpdateReq {
        is_truncate: true,
        ..request(&[], new_len, true)
    };
    let trimmed = engine.update(id, &mut partial).unwrap();
    let trimmed_positions = assert_fixed_layout(&trimmed, 2);
    assert_eq!(trimmed_positions[0], original_positions[0]);
    assert_ne!(trimmed_positions[1], original_positions[1]);
    assert_eq!(partial.pwrite_times, 1);
    assert_content(&trimmed, &original[..new_len], true);

    let appended = payload(BLOCK, 199);
    let grown = engine
        .update(id, &mut request(&appended, new_len, true))
        .unwrap();
    assert_eq!(assert_fixed_layout(&grown, 3)[..2], trimmed_positions);
    assert_content(&grown, &[&original[..new_len], &appended].concat(), true);
    assert_content(&trimmed, &original[..new_len], true);
    assert_content(&shortened, &original[..3 * BLOCK], true);
    assert_content(&initial, &original, true);

    let mut empty = UpdateReq {
        is_truncate: true,
        ..request(&[], 0, true)
    };
    let empty = engine.update(id, &mut empty).unwrap();
    assert_fixed_layout(&empty, 1);
    assert_content(&empty, &[], true);
}

#[test]
fn abandoned_append_preserves_the_persisted_version_across_restart() {
    let dir = tempfile::tempdir().unwrap();
    let id = b"a:pending".as_slice();
    let original = payload(2 * BLOCK + 17, 47);
    let appended = payload(BLOCK + 29, 107);
    let expected = [original.as_slice(), &appended].concat();
    let pending_positions = {
        let engine = Engine::open(&config(&dir, true)).unwrap();
        let committed = engine.update(id, &mut request(&original, 0, true)).unwrap();
        let committed_positions = assert_fixed_layout(&committed, 3);
        let pending = engine
            .update_chunk(id, &mut request(&appended, original.len(), true))
            .unwrap();
        let pending_positions = assert_fixed_layout(&pending.chunk, 4);
        assert_eq!(pending_positions[..3], committed_positions);
        engine
            .persist_chunks(&[&pending], true, &mut Default::default())
            .unwrap();
        drop(pending);

        let replacement = payload(79, 161);
        let mut req = request(&replacement, original.len(), true);
        let abandoned = engine.update_chunk(id, &mut req).unwrap();
        let abandoned_positions = assert_fixed_layout(&abandoned.chunk, 3);
        assert_eq!(abandoned_positions[..2], pending_positions[..2]);
        assert_ne!(abandoned_positions[2], pending_positions[2]);
        assert_eq!(req.pwrite_times, 1);
        assert_content(
            &abandoned.chunk,
            &[original.as_slice(), &replacement].concat(),
            true,
        );
        drop(abandoned);
        assert_content(&committed, &original, true);
        pending_positions
    };

    let engine = Engine::open(&config(&dir, false)).unwrap();
    let committed = engine.get(id).unwrap().unwrap();
    assert_content(&committed, &original, true);
    let mut reads = BTreeMap::from([(id, (GetOption::default(), None))]);
    engine.batch_get(&mut reads, true).unwrap();
    let pending = reads.remove(id).unwrap().1.unwrap();
    assert_eq!(positions(&pending), pending_positions);
    assert_content(&pending, &expected, true);
    engine.handle_uncommitted_chunks(b"a:", 7).unwrap();
    assert_content(&engine.get(id).unwrap().unwrap(), &expected, true);
    assert_content(&committed, &original, true);
    assert_eq!(
        engine.meta_store.query_used_size(b"a:").unwrap(),
        (4 * BLOCK) as u64
    );
}

#[test]
fn overwriting_while_an_append_is_pending_isolates_its_readable_tail() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:pending-reader".as_slice();
    let original = payload(2 * BLOCK + 9, 37);
    let committed = engine.update(id, &mut request(&original, 0, true)).unwrap();
    let pending = engine
        .update_chunk(id, &mut request(b"pending", original.len(), true))
        .unwrap();
    assert_eq!(positions(&pending.chunk), positions(&committed));
    engine
        .persist_chunks(&[&pending], true, &mut Default::default())
        .unwrap();
    let mut reads = BTreeMap::from([(id, (GetOption::default(), None))]);
    engine.batch_get(&mut reads, true).unwrap();
    let pending_reader = reads.remove(id).unwrap().1.unwrap();
    drop(pending);

    let current = engine.update(id, &mut request(b"write", 0, true)).unwrap();
    let current_positions = positions(&current);
    assert_eq!(current_positions[1], positions(&committed)[1]);
    assert_ne!(current_positions[2], positions(&committed)[2]);
    let grown = engine
        .update(id, &mut request(b"another", original.len(), true))
        .unwrap();
    assert_eq!(positions(&grown), current_positions);
    assert_content(
        &pending_reader,
        &[original.as_slice(), b"pending"].concat(),
        true,
    );
    let expected = [b"write", &original[5..], b"another"].concat();
    assert_content(&grown, &expected, true);
}

#[test]
fn repeated_pending_appends_preserve_an_older_pending_reader() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:replaced-pending".as_slice();
    let original = b"original";
    let committed = engine.update(id, &mut request(original, 0, true)).unwrap();

    let first_pending = engine
        .update_chunk(id, &mut request(b"one", original.len(), true))
        .unwrap();
    assert_eq!(first_pending.meta().pos, committed.meta().pos);
    engine
        .persist_chunks(&[&first_pending], true, &mut Default::default())
        .unwrap();
    let mut reads = BTreeMap::from([(id, (GetOption::default(), None))]);
    engine.batch_get(&mut reads, true).unwrap();
    let first_reader = reads.remove(id).unwrap().1.unwrap();
    drop(first_pending);

    let second_pending = engine
        .update_chunk(id, &mut request(b"two", original.len(), true))
        .unwrap();
    assert_ne!(second_pending.meta().pos, committed.meta().pos);
    engine
        .persist_chunks(&[&second_pending], true, &mut Default::default())
        .unwrap();
    drop(second_pending);

    let third_pending = engine
        .update_chunk(id, &mut request(b"end", original.len(), true))
        .unwrap();
    assert_content(&first_reader, b"originalone", true);
    assert_ne!(third_pending.meta().pos, committed.meta().pos);
    assert_content(&third_pending.chunk, b"originalend", true);
}

#[test]
fn failed_overwrite_leaves_committed_extents_and_releases_partial_allocations() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&config(&dir, true)).unwrap();
    let id = b"a:failure";
    let original = payload(2 * BLOCK, 57);
    let committed = engine.update(id, &mut request(&original, 0, true)).unwrap();
    let committed_meta = committed.meta().clone();
    let allocator = engine.allocators.select_by_pos(committed_meta.pos).unwrap();
    let held: Vec<_> = (0..253)
        .map(|index| {
            let owner = ChunkOwner::from_chunk_id(format!("b:held/{index}").as_bytes());
            allocator.allocate(owner, false).unwrap()
        })
        .collect();
    // Keep an ordinary allocation's fallback available while the 64 KiB class
    // has only one free slot. Crossing the boundary needs two 64 KiB slots.
    drop(
        engine
            .allocators
            .allocate(
                ChunkOwner::from_chunk_id(b"b:pool"),
                CHUNK_SIZE_NORMAL,
                true,
            )
            .unwrap(),
    );
    engine.allow_to_allocate.store(false, Ordering::Release);
    let before = engine.used_size();
    let mut req = request(b"cross", BLOCK - 1, true);
    assert!(matches!(engine.update(id, &mut req), Err(Error::NoSpace)));
    let after = engine.used_size();
    assert_eq!(after.reserved_size, before.reserved_size);
    assert_eq!(after.position_count, before.position_count);
    assert_eq!(after.position_rc, before.position_rc);
    assert_eq!(
        engine.meta_store.get_chunk_meta(id).unwrap(),
        Some(committed_meta.clone())
    );
    assert_content(&committed, &original, true);
    drop(held);

    let mut req = request(b"bad checksum", BLOCK + 3, true);
    req.checksum ^= 1;
    assert!(matches!(
        engine.update(id, &mut req),
        Err(Error::ChecksumMismatch(_))
    ));
    assert_eq!(
        req.out_checksum_mismatch_source,
        ChecksumMismatchSource::IncomingWrite as u8
    );
    assert_content(&committed, &original, true);

    committed.pwrite(&[0xff; 4096], BLOCK as u32, true).unwrap();
    let mut req = request(b"local overwrite", BLOCK + 3, true);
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
        Some(committed_meta)
    );
    assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
}
