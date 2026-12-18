mod common;

use chunk_engine::*;
use std::sync::Arc;

fn move_from_snapshot(engine: &Engine, snapshot: &RocksDBIterator<'_>) -> Option<ChunkArc> {
    let pos = MetaKey::parse_pos_to_chunk_key(snapshot.key().unwrap()).unwrap();
    engine
        .move_chunk(snapshot.value().unwrap(), Some(pos))
        .unwrap()
}

fn assert_chunk_data(chunk: &Chunk, expected: &[u8]) {
    assert_eq!(chunk.meta().len, expected.len() as u32);
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    if chunk.is_inline() {
        assert_eq!(
            chunk.meta().inline_data.as_ref().unwrap().as_ref(),
            expected
        );
    } else {
        let len = expected.len().next_multiple_of(ALIGN_SIZE.into());
        let mut data = create_aligned_vec(Size::from(len));
        chunk.pread(&mut data, 0, false).unwrap();
        assert_eq!(&data[..expected.len()], expected);
    }
}

fn assert_position_absent(engine: &Engine, pos: Position) {
    let key = MetaKey::pos_to_chunk_key(pos);
    let mut current = engine.meta_store.iterator();
    current.seek(&key).unwrap();
    assert_ne!(current.key(), Some(key.as_ref()));
}

#[test]
fn stale_compaction_snapshot_skips_disk_to_inline_conversion() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let chunk_id = b"disk-to-inline";
    let disk_data = [0x11; 8192];
    let source = engine
        .write(chunk_id, &disk_data, 0, crc32c::crc32c(&disk_data))
        .unwrap();
    let source_pos = source.meta().pos;
    let group_id = source_pos.group_id();

    // Capture the real position-to-ID iterator before the foreground commit.
    let mut snapshot = engine.meta_store.iterator();
    snapshot
        .seek(MetaKey::group_to_chunks_key_prefix(group_id))
        .unwrap();
    assert_eq!(
        MetaKey::parse_pos_to_chunk_key(snapshot.key().unwrap()).unwrap(),
        source_pos
    );
    assert_eq!(snapshot.value().unwrap(), chunk_id);

    let inline_data = [0x1d; 29];
    let inline = engine
        .update(
            chunk_id,
            &mut UpdateReq {
                inline_chunk: true,
                is_put: true,
                data: inline_data.as_ptr() as _,
                length: inline_data.len() as _,
                checksum: crc32c::crc32c(&inline_data),
                ..Default::default()
            },
        )
        .unwrap();
    assert!(inline.is_inline());
    assert_position_absent(&engine, source_pos);
    let saved_meta = engine.meta_store.get_chunk_meta(chunk_id).unwrap();
    let saved_used_size = engine.used_size();
    let saved_prefix_used_size = engine.meta_store.query_used_size(&[]).unwrap();

    // Attempt relocation using the ID and position from the stale index entry.
    assert!(move_from_snapshot(&engine, &snapshot).is_none());

    let current = engine.get(chunk_id).unwrap().unwrap();
    assert!(Arc::ptr_eq(&inline, &current));
    assert_chunk_data(&current, &inline_data);
    assert_eq!(
        engine.meta_store.get_chunk_meta(chunk_id).unwrap(),
        saved_meta
    );
    assert_eq!(engine.used_size(), saved_used_size);
    assert_eq!(
        engine.meta_store.query_used_size(&[]).unwrap(),
        saved_prefix_used_size
    );
    assert_chunk_data(&source, &disk_data);
}

#[test]
fn stale_compaction_snapshot_skips_cow_replacement() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let chunk_id = b"disk-to-disk";
    let original_data = [0x23; 8192];
    let source = engine
        .write(chunk_id, &original_data, 0, crc32c::crc32c(&original_data))
        .unwrap();
    let source_pos = source.meta().pos;
    let mut snapshot = engine.meta_store.iterator();
    snapshot
        .seek(MetaKey::group_to_chunks_key_prefix(source_pos.group_id()))
        .unwrap();
    assert_eq!(
        MetaKey::parse_pos_to_chunk_key(snapshot.key().unwrap()).unwrap(),
        source_pos
    );
    assert_eq!(snapshot.value().unwrap(), chunk_id);

    let replacement_data = [0x47; 8192];
    let replacement = engine
        .write(
            chunk_id,
            &replacement_data,
            0,
            crc32c::crc32c(&replacement_data),
        )
        .unwrap();
    assert_ne!(replacement.meta().pos, source_pos);
    assert_position_absent(&engine, source_pos);
    let saved_meta = engine.meta_store.get_chunk_meta(chunk_id).unwrap();
    let saved_used_size = engine.used_size();
    let saved_prefix_used_size = engine.meta_store.query_used_size(&[]).unwrap();

    assert!(move_from_snapshot(&engine, &snapshot).is_none());
    let current = engine.get(chunk_id).unwrap().unwrap();
    assert!(Arc::ptr_eq(&replacement, &current));
    assert_eq!(
        engine.meta_store.get_chunk_meta(chunk_id).unwrap(),
        saved_meta
    );
    assert_eq!(engine.used_size(), saved_used_size);
    assert_eq!(
        engine.meta_store.query_used_size(&[]).unwrap(),
        saved_prefix_used_size
    );
    assert_chunk_data(&current, &replacement_data);

    // A fresh snapshot still relocates the current disk version successfully.
    let mut fresh = engine.meta_store.iterator();
    fresh
        .seek(MetaKey::pos_to_chunk_key(replacement.meta().pos))
        .unwrap();
    let moved = move_from_snapshot(&engine, &fresh).unwrap();
    assert!(Arc::ptr_eq(&moved, &engine.get(chunk_id).unwrap().unwrap()));
    assert_ne!(moved.meta().pos, replacement.meta().pos);
    let mut expected_meta = replacement.meta().clone();
    expected_meta.pos = moved.meta().pos;
    assert_eq!(moved.meta(), &expected_meta);
    assert_chunk_data(&moved, &replacement_data);
    assert_chunk_data(&replacement, &replacement_data);
    assert_chunk_data(&source, &original_data);
}

#[test]
fn inline_move_and_copy_do_not_allocate_disk_space() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let chunk_id = b"inline";
    let data = b"inline data";
    let inline = engine
        .update(
            chunk_id,
            &mut UpdateReq {
                inline_chunk: true,
                data: data.as_ptr() as _,
                length: data.len() as _,
                checksum: crc32c::crc32c(data),
                ..Default::default()
            },
        )
        .unwrap();
    let saved_meta = engine.meta_store.get_chunk_meta(chunk_id).unwrap();
    assert_eq!(engine.used_size(), UsedSize::default());

    assert!(engine.move_chunk(chunk_id, None).unwrap().is_none());
    assert!(matches!(
        inline.copy_chunk(&engine.allocators),
        Err(Error::InvalidArg(_))
    ));

    let current = engine.get(chunk_id).unwrap().unwrap();
    assert!(Arc::ptr_eq(&inline, &current));
    assert_chunk_data(&current, data);
    assert_eq!(
        engine.meta_store.get_chunk_meta(chunk_id).unwrap(),
        saved_meta
    );
    assert_eq!(engine.used_size(), UsedSize::default());
    assert_eq!(engine.meta_store.query_used_size(&[]).unwrap(), 0);
}

#[test]
fn compaction_reports_no_progress_for_a_group_retained_only_by_old_references() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let chunk_id = b"retained-old-version";
    let disk_data = [0x71; 8192];
    let old_chunk = engine
        .write(chunk_id, &disk_data, 0, crc32c::crc32c(&disk_data))
        .unwrap();
    let inline_data = b"current inline version";
    let current = engine
        .update(
            chunk_id,
            &mut UpdateReq {
                inline_chunk: true,
                is_put: true,
                data: inline_data.as_ptr() as _,
                length: inline_data.len() as _,
                checksum: crc32c::crc32c(inline_data),
                ..Default::default()
            },
        )
        .unwrap();
    assert_position_absent(&engine, old_chunk.meta().pos);
    let before = engine.used_size();
    assert_eq!(before.active_groups, 1);

    // The old reference keeps the group active after the current chunk moves inline.
    for _ in 0..2 {
        assert_eq!(
            engine.compact_groups(0, false),
            CompactGroupsResult::default()
        );
        assert_eq!(engine.used_size(), before);
        assert_chunk_data(&old_chunk, &disk_data);
        assert!(Arc::ptr_eq(
            &current,
            &engine.get(chunk_id).unwrap().unwrap()
        ));
    }

    drop(old_chunk);
    assert_eq!(engine.used_size().active_groups, 0);
    assert_eq!(
        engine.compact_groups(0, false),
        CompactGroupsResult::default()
    );
}

#[test]
fn compaction_uses_byte_threshold_and_reports_relocation_writes() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let data = [0x37; 8192];
    let ids = [b"move-first".as_slice(), b"move-second".as_slice()];
    let old_positions: Vec<_> = ids
        .iter()
        .map(|id| {
            engine
                .write(id, &data, 0, crc32c::crc32c(&data))
                .unwrap()
                .meta()
                .pos
        })
        .collect();
    assert_eq!(old_positions[0].group_id(), old_positions[1].group_id());

    let reserved_bytes = CHUNK_SIZE_SMALL.0 * (u64::from(GroupId::COUNT) - ids.len() as u64);
    assert_eq!(engine.used_size().reserved_size.0, reserved_bytes);
    assert_eq!(
        engine.compact_groups(reserved_bytes, false),
        CompactGroupsResult::default()
    );
    for (id, &old_pos) in ids.iter().zip(&old_positions) {
        assert_eq!(engine.get(id).unwrap().unwrap().meta().pos, old_pos);
    }

    // Relocation writes each destination slot, including its zero-filled tail.
    assert_eq!(
        engine.compact_groups(reserved_bytes - 1, false),
        CompactGroupsResult {
            compacted_groups: 1,
            write_bytes: CHUNK_SIZE_SMALL.0 * ids.len() as u64,
        }
    );
    for (id, old_pos) in ids.iter().zip(old_positions) {
        let moved = engine.get(id).unwrap().unwrap();
        assert_ne!(moved.meta().pos.group_id(), old_pos.group_id());
        assert_position_absent(&engine, old_pos);
        assert_chunk_data(&moved, &data);
    }
}

#[test]
fn compaction_moves_only_segmented_extents_in_the_selected_group() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let chunk_id = b"segmented";
    let group_slots = GroupId::COUNT as usize;
    let block_size = CHUNK_SIZE_SMALL.0 as usize;
    let mut data = vec![0x81; (group_slots + 1) * block_size + 17];
    // Distinct blocks expose ordering errors during relocation.
    for (index, block) in data.chunks_mut(block_size).enumerate() {
        block[..2].copy_from_slice(&(index as u16).to_le_bytes());
    }
    let reader = engine
        .update(
            chunk_id,
            &mut UpdateReq {
                data: data.as_ptr() as _,
                length: data.len() as _,
                without_checksum: true,
                use_64kib_extents: true,
                ..Default::default()
            },
        )
        .unwrap();
    let positions = reader.meta().positions().collect::<Vec<_>>();
    assert_eq!(positions.len(), group_slots + 2);
    let source_group = positions[group_slots].group_id();
    assert_eq!(positions[group_slots + 1].group_id(), source_group);

    assert_eq!(
        engine.compact_groups(0, false),
        CompactGroupsResult {
            compacted_groups: 1,
            write_bytes: 2 * CHUNK_SIZE_SMALL.0,
        }
    );
    let current = engine.get(chunk_id).unwrap().unwrap();
    let current_positions = current.meta().positions().collect::<Vec<_>>();
    assert_eq!(current_positions.len(), positions.len());
    assert_eq!(&current_positions[..group_slots], &positions[..group_slots]);
    for (&pos, &old_pos) in current_positions[group_slots..]
        .iter()
        .zip(&positions[group_slots..])
    {
        assert_eq!(pos.chunk_size(), CHUNK_SIZE_SMALL);
        assert_ne!(pos.group_id(), source_group);
        assert_position_absent(&engine, old_pos);
    }
    assert_eq!(
        engine.meta_store.query_used_size(&[]).unwrap(),
        reader.capacity() as u64
    );
    assert_chunk_data(&reader, &data);
    assert_chunk_data(&current, &data);
}

#[test]
fn moving_a_legacy_extent_preserves_the_64kib_append_layout() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let chunk_id = b"mixed";
    let mut expected = vec![0x64; 96 * 1024];
    drop(
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    data: expected.as_ptr() as _,
                    length: expected.len() as _,
                    without_checksum: true,
                    exact_chunk_size: true,
                    ..Default::default()
                },
            )
            .unwrap(),
    );
    let suffix = vec![0x7a; CHUNK_SIZE_SMALL.0 as usize + 17];
    let original = engine
        .update(
            chunk_id,
            &mut UpdateReq {
                data: suffix.as_ptr() as _,
                length: suffix.len() as _,
                offset: expected.len() as _,
                without_checksum: true,
                use_64kib_extents: true,
                ..Default::default()
            },
        )
        .unwrap();
    expected.extend_from_slice(&suffix);
    let old_pos = original.meta().pos;
    assert_eq!(old_pos.chunk_size(), Size::kibibyte(96));
    assert_eq!(original.meta().additional_positions.len(), 2);

    let moved = engine.move_chunk(chunk_id, Some(old_pos)).unwrap().unwrap();
    assert_ne!(moved.meta().pos, old_pos);
    assert_eq!(moved.meta().pos.chunk_size(), old_pos.chunk_size());
    assert_eq!(
        moved.meta().additional_positions,
        original.meta().additional_positions
    );
    assert_position_absent(&engine, old_pos);
    assert_chunk_data(&moved, &expected);
}

#[test]
fn compaction_reports_writes_before_a_group_scan_fails() {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    let chunk_id = b"move-before-scan-error";
    let data = [0x37; 8192];
    let old_pos = engine
        .write(chunk_id, &data, 0, crc32c::crc32c(&data))
        .unwrap()
        .meta()
        .pos;

    // The malformed key shares the group's prefix and sorts after the real entry.
    let mut malformed_key = MetaKey::pos_to_chunk_key(old_pos).as_ref().to_vec();
    malformed_key.push(0);
    let mut batch = RocksDB::new_write_batch();
    batch.put(malformed_key, chunk_id);
    engine.meta_store.write(batch, true).unwrap();

    assert_eq!(
        engine.compact_groups(0, false),
        CompactGroupsResult {
            compacted_groups: 0,
            write_bytes: CHUNK_SIZE_SMALL.0,
        }
    );
    let moved = engine.get(chunk_id).unwrap().unwrap();
    assert_ne!(moved.meta().pos, old_pos);
    assert_position_absent(&engine, old_pos);
    assert_chunk_data(&moved, &data);
}
