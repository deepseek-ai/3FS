mod common;

use chunk_engine::{
    AlignedBuffer, Chunk, ChunkOwner, Engine, EngineConfig, Error, UpdateReq, FRAGMENT_SIZE,
};
use std::sync::atomic::Ordering;

const PAGE: usize = 4096;

fn open_engine(dir: &tempfile::TempDir) -> Engine {
    Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap()
}

fn assert_contents(chunk: &Chunk, expected: &[u8], use_normal_fd: bool) -> AlignedBuffer {
    assert_eq!(chunk.meta().len as usize, expected.len());
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    let fragments: Vec<_> = expected.chunks(FRAGMENT_SIZE).map(crc32c::crc32c).collect();
    assert_eq!(chunk.meta().fragment_checksums.as_slice(), fragments);

    let mut actual = AlignedBuffer::new(chunk.capacity() as usize);
    chunk.pread(&mut actual, 0, use_normal_fd).unwrap();
    assert_eq!(&actual[..expected.len()], expected);
    actual
}

#[test]
fn shrinking_truncate_and_append_preserve_an_in_flight_read() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let mut source = AlignedBuffer::new(2 * FRAGMENT_SIZE + 29);
    for (index, byte) in source.iter_mut().enumerate() {
        *byte = (index % 251 + 1) as u8;
    }
    let original = &source[..2 * FRAGMENT_SIZE + 29];

    for use_normal_fd in [false, true] {
        for exact_chunk_size in [false, true] {
            for (new_len, standard_capacity, exact_capacity) in [
                (0, 64 * 1024, 32 * 1024),
                (2 * PAGE, 64 * 1024, 32 * 1024),
                (FRAGMENT_SIZE + 13, 128 * 1024, 68 * 1024),
            ] {
                let id = format!("truncate/{use_normal_fd}/{exact_chunk_size}/{new_len}");
                let mut req = UpdateReq {
                    length: original.len() as u32,
                    data: original.as_ptr() as u64,
                    checksum: crc32c::crc32c(original),
                    exact_chunk_size,
                    use_normal_fd,
                    ..Default::default()
                };
                drop(engine.update(id.as_bytes(), &mut req).unwrap());

                // A read has acquired its version but has not finished its I/O.
                // Both foreground write transactions finish before it resumes.
                let reading = engine.get(id.as_bytes()).unwrap().unwrap();
                let old_pos = reading.meta().pos;
                let mut req = UpdateReq {
                    is_truncate: true,
                    offset: new_len as u32,
                    exact_chunk_size,
                    use_normal_fd,
                    ..Default::default()
                };
                let shortened = engine.update(id.as_bytes(), &mut req).unwrap();
                let shortened_pos = shortened.meta().pos;
                assert_ne!(shortened_pos, old_pos, "{id}");
                assert_eq!(
                    shortened.capacity(),
                    if exact_chunk_size {
                        exact_capacity
                    } else {
                        standard_capacity
                    },
                    "{id}"
                );
                assert_eq!(req.copy_on_write_times, 1, "{id}");
                assert_eq!(req.allocate_times, 1, "{id}");
                assert_eq!(req.pwrite_times, 1, "{id}");
                assert_eq!(shortened.meta().chunk_ver, 2, "{id}");
                let actual = assert_contents(&shortened, &original[..new_len], use_normal_fd);
                assert!(actual[new_len..].iter().all(|&byte| byte == 0), "{id}");
                drop(shortened);

                // This append fits in the new slot and must remain in place.
                // Before the fix it would overwrite the old reader's tail.
                let appended = [0xa7; 31];
                let mut req = UpdateReq {
                    offset: new_len as u32,
                    length: appended.len() as u32,
                    data: appended.as_ptr() as u64,
                    checksum: crc32c::crc32c(&appended),
                    exact_chunk_size,
                    use_normal_fd,
                    ..Default::default()
                };
                let current = engine.update(id.as_bytes(), &mut req).unwrap();
                assert_eq!(current.meta().pos, shortened_pos, "{id}");
                assert_eq!(req.copy_on_write_times, 0, "{id}");
                assert_eq!(current.meta().chunk_ver, 3, "{id}");
                let mut expected = original[..new_len].to_vec();
                expected.extend_from_slice(&appended);
                assert_contents(&current, &expected, use_normal_fd);
                drop(current);

                assert_contents(&reading, original, use_normal_fd);
                drop(reading);
            }
        }
    }
}

#[test]
fn repeated_shrinking_truncates_do_not_grow_the_slot() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let original = [0x74; 2 * PAGE];
    let chunk = engine
        .update(
            b"repeated_shrink",
            &mut UpdateReq {
                length: original.len() as u32,
                data: original.as_ptr() as u64,
                checksum: crc32c::crc32c(&original),
                use_normal_fd: true,
                ..Default::default()
            },
        )
        .unwrap();
    assert_eq!(chunk.capacity(), 64 * 1024);
    drop(chunk);
    let allocated_size = engine.used_size().allocated_size;

    for new_len in [4096, 2048, 1024, 512, 256, 128, 0] {
        let chunk = engine
            .update(
                b"repeated_shrink",
                &mut UpdateReq {
                    is_truncate: true,
                    offset: new_len as u32,
                    use_normal_fd: true,
                    ..Default::default()
                },
            )
            .unwrap();
        assert_eq!(chunk.capacity(), 64 * 1024, "truncate to {new_len}");
        assert_eq!(engine.used_size().allocated_size, allocated_size);
        assert_contents(&chunk, &original[..new_len], true);
    }
}

#[test]
fn unchanged_length_and_extend_only_requests_keep_the_position() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let original = [0x53; 2 * PAGE];
    let mut req = UpdateReq {
        length: original.len() as u32,
        data: original.as_ptr() as u64,
        checksum: crc32c::crc32c(&original),
        use_normal_fd: true,
        ..Default::default()
    };
    let chunk = engine.update(b"unchanged", &mut req).unwrap();
    let pos = chunk.meta().pos;
    drop(chunk);

    for (length, is_extend) in [(original.len(), false), (13, true)] {
        let mut req = UpdateReq {
            is_truncate: true,
            is_extend,
            offset: length as u32,
            use_normal_fd: true,
            ..Default::default()
        };
        let chunk = engine.update(b"unchanged", &mut req).unwrap();
        assert_eq!(chunk.meta().pos, pos);
        assert_eq!(req.copy_on_write_times, 0);
        assert_eq!(req.allocate_times, 0);
        assert_eq!(req.pwrite_times, 0);
        assert_contents(&chunk, &original, true);
    }

    let mut req = UpdateReq {
        is_truncate: true,
        is_extend: true,
        offset: (original.len() + 17) as u32,
        use_normal_fd: true,
        ..Default::default()
    };
    let extended = engine.update(b"unchanged", &mut req).unwrap();
    assert_eq!(extended.meta().pos, pos);
    assert_eq!(req.copy_on_write_times, 0);
    assert_eq!(req.allocate_times, 0);
    let mut expected = original.to_vec();
    expected.resize(req.offset as usize, 0);
    assert_contents(&extended, &expected, true);
    drop(extended);

    // A nonempty write with the truncate flag retains its existing overwrite
    // semantics: replace these bytes, without discarding the remaining tail.
    let replacement = [0xb9; 7];
    let mut req = UpdateReq {
        is_truncate: true,
        offset: 13,
        length: replacement.len() as u32,
        data: replacement.as_ptr() as u64,
        checksum: crc32c::crc32c(&replacement),
        use_normal_fd: true,
        ..Default::default()
    };
    let overwritten = engine.update(b"unchanged", &mut req).unwrap();
    assert_ne!(overwritten.meta().pos, pos);
    expected[13..13 + replacement.len()].copy_from_slice(&replacement);
    assert_contents(&overwritten, &expected, true);
}

#[test]
fn shrinking_truncate_without_a_free_slot_preserves_the_committed_chunk() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let id = b"no_space";
    let original = [0x6b; 4 * PAGE];
    let mut req = UpdateReq {
        length: original.len() as u32,
        data: original.as_ptr() as u64,
        checksum: crc32c::crc32c(&original),
        use_normal_fd: true,
        ..Default::default()
    };
    let chunk = engine.update(id, &mut req).unwrap();
    let old_pos = chunk.meta().pos;
    drop(chunk);

    // Reserve every other slot in the group, then disallow new groups so a
    // shrinking truncate cannot allocate its replacement position.
    let allocator = engine.allocators.select_by_pos(old_pos).unwrap();
    let mut pending = Vec::new();
    for index in 0..255 {
        let owner = ChunkOwner::from_chunk_id(format!("pending/{index}").as_bytes());
        pending.push(allocator.allocate(owner, false).unwrap());
    }
    engine.allow_to_allocate.store(false, Ordering::Release);
    let before = engine.used_size();
    let old_meta = engine.meta_store.get_chunk_meta(id).unwrap();
    let mut req = UpdateReq {
        is_truncate: true,
        offset: (2 * PAGE) as u32,
        use_normal_fd: true,
        ..Default::default()
    };
    assert!(matches!(engine.update(id, &mut req), Err(Error::NoSpace)));
    assert_eq!(engine.used_size(), before);
    assert_eq!(engine.meta_store.get_chunk_meta(id).unwrap(), old_meta);
    assert!(engine.query_uncommitted_chunks(b"").unwrap().is_empty());
    assert_contents(&engine.get(id).unwrap().unwrap(), &original, true);

    // A free slot in the resulting size class is enough for truncation.
    drop(pending.pop());
    let mut req = UpdateReq {
        is_truncate: true,
        offset: (2 * PAGE) as u32,
        use_normal_fd: true,
        ..Default::default()
    };
    let shortened = engine.update(id, &mut req).unwrap();
    assert_ne!(shortened.meta().pos, old_pos);
    assert_eq!(shortened.capacity(), 64 * 1024);
    assert_eq!(shortened.meta().chunk_ver, 2);
    assert_contents(&shortened, &original[..2 * PAGE], true);
}

#[test]
fn abandoned_truncate_releases_its_slot_and_cannot_shrink_in_place() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let id = b"abandoned";
    let original = [0x3d; 4 * PAGE];
    let mut req = UpdateReq {
        length: original.len() as u32,
        data: original.as_ptr() as u64,
        checksum: crc32c::crc32c(&original),
        use_normal_fd: true,
        ..Default::default()
    };
    let current = engine.update(id, &mut req).unwrap();
    let old_meta = current.meta().clone();

    let mut direct = current.as_ref().clone();
    let mut req = UpdateReq {
        is_truncate: true,
        offset: (2 * PAGE) as u32,
        use_normal_fd: true,
        ..Default::default()
    };
    assert!(matches!(
        direct.safe_write(&[], &mut req),
        Err(Error::InvalidArg(_))
    ));
    assert_eq!(direct.meta(), &old_meta);
    drop(direct);
    drop(current);

    let before = engine.used_size();
    let mut req = UpdateReq {
        is_truncate: true,
        offset: (2 * PAGE) as u32,
        use_normal_fd: true,
        ..Default::default()
    };
    let writing = engine.update_chunk(id, &mut req).unwrap();
    assert_ne!(writing.meta().pos, old_meta.pos);
    assert_contents(&writing.chunk, &original[..2 * PAGE], true);
    // Abandon before persistence; the new slot must return to the allocator.
    drop(writing);
    assert_eq!(engine.used_size(), before);
    assert_eq!(
        engine.meta_store.get_chunk_meta(id).unwrap(),
        Some(old_meta)
    );
    assert!(engine.query_uncommitted_chunks(b"").unwrap().is_empty());
    assert_contents(&engine.get(id).unwrap().unwrap(), &original, true);
}

#[test]
fn overwrites_put_and_resync_allocate_only_the_resulting_size_class() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let original = vec![0x41; 70 * 1024 + 29];
    let overwrite = [0xa3; PAGE];
    let replacement = vec![0x72; PAGE + 13];

    for use_normal_fd in [false, true] {
        for exact_chunk_size in [false, true] {
            for is_syncing in [false, true] {
                let id = format!("cow_capacity/{use_normal_fd}/{exact_chunk_size}/{is_syncing}");
                let request = |data: &[u8], offset| UpdateReq {
                    data: data.as_ptr() as u64,
                    length: data.len() as u32,
                    offset,
                    checksum: crc32c::crc32c(data),
                    exact_chunk_size,
                    use_normal_fd,
                    ..Default::default()
                };
                let original_reader = engine
                    .update(id.as_bytes(), &mut request(&original, 0))
                    .unwrap();
                let mut previous = original_reader.clone();
                let mut expected = original.clone();
                expected[PAGE..2 * PAGE].copy_from_slice(&overwrite);

                // Repeated partial overwrites must preserve the size class rather
                // than derive a progressively larger allocation from old capacity.
                for _ in 0..4 {
                    let mut req = request(&overwrite, PAGE as u32);
                    let current = engine.update(id.as_bytes(), &mut req).unwrap();
                    assert_eq!(
                        current.capacity(),
                        if exact_chunk_size {
                            72 * 1024
                        } else {
                            128 * 1024
                        }
                    );
                    assert_ne!(current.meta().pos, previous.meta().pos);
                    assert_eq!(req.copy_on_write_times, 1);
                    assert_eq!(current.meta().positions().count(), 1);
                    assert_contents(&current, &expected, use_normal_fd);
                    previous = current;
                }
                assert_contents(&original_reader, &original, use_normal_fd);
                let overwritten_reader = previous.clone();

                // Whole-chunk replacement uses its smaller payload size, and
                // repeated PUT/resync operations retain that class as well.
                for version in 100..103 {
                    let mut req = request(&replacement, 0);
                    req.is_put = !is_syncing;
                    req.is_syncing = is_syncing;
                    if is_syncing {
                        req.update_ver = version;
                    }
                    let current = engine.update(id.as_bytes(), &mut req).unwrap();
                    assert_eq!(
                        current.capacity(),
                        if exact_chunk_size {
                            32 * 1024
                        } else {
                            64 * 1024
                        }
                    );
                    assert_ne!(current.meta().pos, previous.meta().pos);
                    assert_eq!(req.copy_on_write_times, 1);
                    assert_eq!(req.copy_on_write_read_times, 0);
                    assert_eq!(current.meta().positions().count(), 1);
                    let actual = assert_contents(&current, &replacement, use_normal_fd);
                    assert!(actual[replacement.len()..].iter().all(|&byte| byte == 0));
                    previous = current;
                }
                assert_contents(&overwritten_reader, &expected, use_normal_fd);
                assert_contents(&original_reader, &original, use_normal_fd);
            }
        }
    }
}
