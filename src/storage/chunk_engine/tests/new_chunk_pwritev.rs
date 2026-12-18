mod common;

use chunk_engine::{
    AlignedBuffer, Chunk, ChunkArc, Engine, EngineConfig, UpdateReq, FRAGMENT_SIZE,
};

const PAGE: usize = 4096;

fn open_engine(dir: &tempfile::TempDir) -> Engine {
    Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap()
}

fn update(engine: &Engine, id: &[u8], req: &mut UpdateReq) -> ChunkArc {
    let writing = engine.update_chunk(id, req).unwrap();
    engine
        .persist_chunks(&[&writing], false, &mut Default::default())
        .unwrap();
    engine.commit_chunk(writing, false).unwrap()
}

fn assert_contents(chunk: &Chunk, expected: &[u8], use_normal_fd: bool) -> AlignedBuffer {
    assert_eq!(chunk.meta().len as usize, expected.len());
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    let fragments: Vec<_> = expected.chunks(FRAGMENT_SIZE).map(crc32c::crc32c).collect();
    assert_eq!(chunk.meta().fragment_checksums.as_slice(), fragments);

    let mut actual = AlignedBuffer::new(chunk.capacity() as usize);
    actual.fill(0xff);
    chunk.pread(&mut actual, 0, use_normal_fd).unwrap();
    assert_eq!(&actual[..expected.len()], expected);
    actual
}

#[test]
fn new_slots_write_data_gap_and_zero_tail_once() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let mut source = AlignedBuffer::new(2 * FRAGMENT_SIZE);
    for (index, byte) in source.iter_mut().enumerate() {
        *byte = (index % 251 + 1) as u8;
    }

    // The unaligned-address write fills the thread-local scratch buffer with
    // nonzero bytes. The immediately following small write must clear its last
    // partial page rather than leaking those bytes into the new slot's tail.
    let cases = [
        ("unaligned_address", 0, FRAGMENT_SIZE + PAGE, 1, false),
        ("reused_buffer_small", 0, 17, 1, false),
        ("aligned_with_tail", 0, PAGE, 0, false),
        ("aligned_gap", FRAGMENT_SIZE, PAGE, 0, false),
        ("full_slot", PAGE, FRAGMENT_SIZE - PAGE, 0, false),
        ("unaligned_length", 0, FRAGMENT_SIZE + 13, 0, false),
        ("unaligned_gap", FRAGMENT_SIZE - 13, 2 * PAGE, 0, false),
        ("empty", 0, 0, 0, false),
        ("aligned_gap_only", FRAGMENT_SIZE + PAGE, 0, 0, false),
        ("unaligned_gap_only", FRAGMENT_SIZE + 13, 0, 0, false),
        ("exact_full_slot", PAGE, FRAGMENT_SIZE, 0, true),
        ("exact_partial_page", PAGE, FRAGMENT_SIZE + 13, 1, true),
    ];
    for use_normal_fd in [false, true] {
        for (name, offset, length, source_offset, exact_chunk_size) in cases {
            let id = format!("{name}/{use_normal_fd}");
            let data = &source[source_offset..source_offset + length];
            let mut req = UpdateReq {
                offset: offset as u32,
                length: length as u32,
                data: data.as_ptr() as u64,
                checksum: crc32c::crc32c(data),
                exact_chunk_size,
                use_normal_fd,
                ..Default::default()
            };
            let chunk = update(&engine, id.as_bytes(), &mut req);
            let mut expected = vec![0; offset];
            expected.extend_from_slice(data);
            let expected_capacity = if exact_chunk_size {
                expected.len().next_multiple_of(PAGE)
            } else {
                expected.len().max(FRAGMENT_SIZE).next_power_of_two()
            };
            assert_eq!(chunk.capacity() as usize, expected_capacity, "{id}");
            assert_eq!(req.pwrite_times, 1, "{id}");
            assert_eq!(req.allocate_times, 1, "{id}");
            assert_eq!(req.pread_times, 0, "{id}");
            assert_eq!(req.copy_on_write_times, 0, "{id}");
            assert_eq!(req.out_checksum, crc32c::crc32c(&expected), "{id}");
            assert_eq!(chunk.meta().chunk_ver, 1, "{id}");
            let actual = assert_contents(&chunk, &expected, use_normal_fd);
            assert!(
                actual[expected.len()..].iter().all(|&byte| byte == 0),
                "slot tail contains nonzero bytes for {id}"
            );
        }
    }
}

#[test]
fn combined_gap_write_preserves_existing_data_and_later_updates() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let mut source = AlignedBuffer::new(FRAGMENT_SIZE + PAGE);
    source.fill(0xa7);

    for use_normal_fd in [false, true] {
        let id = format!("append/{use_normal_fd}");
        let mut req = UpdateReq {
            length: source.len() as u32,
            data: source.as_ptr() as u64,
            checksum: crc32c::crc32c(&source),
            use_normal_fd,
            ..Default::default()
        };
        let chunk = update(&engine, id.as_bytes(), &mut req);
        let pos = chunk.meta().pos;
        let mut expected = source.to_vec();

        let offset = expected.len() + 2 * PAGE;
        let data = &source[..PAGE];
        let mut req = UpdateReq {
            offset: offset as u32,
            length: data.len() as u32,
            data: data.as_ptr() as u64,
            checksum: crc32c::crc32c(data),
            use_normal_fd,
            ..Default::default()
        };
        let chunk = update(&engine, id.as_bytes(), &mut req);
        expected.resize(offset, 0);
        expected.extend_from_slice(data);
        assert_eq!(chunk.meta().pos, pos);
        assert_eq!(req.pwrite_times, 1);
        assert_eq!(req.allocate_times, 0);
        assert_eq!(req.pread_times, 0);
        let actual = assert_contents(&chunk, &expected, use_normal_fd);
        assert!(actual[expected.len()..].iter().all(|&byte| byte == 0));

        // Append through the scratch buffer, then append once more to exercise
        // the read/modify/write of the existing final partial page.
        for data in [b"first partial append".as_slice(), b"second append"] {
            let mut req = UpdateReq {
                offset: expected.len() as u32,
                length: data.len() as u32,
                data: data.as_ptr() as u64,
                checksum: crc32c::crc32c(data),
                use_normal_fd,
                ..Default::default()
            };
            let chunk = update(&engine, id.as_bytes(), &mut req);
            expected.extend_from_slice(data);
            assert_eq!(chunk.meta().pos, pos);
            assert_eq!(req.pwrite_times, 1);
            assert_eq!(req.allocate_times, 0);
            assert_contents(&chunk, &expected, use_normal_fd);
        }

        let mut req = UpdateReq {
            is_truncate: true,
            offset: (FRAGMENT_SIZE + 13) as u32,
            use_normal_fd,
            ..Default::default()
        };
        let chunk = update(&engine, id.as_bytes(), &mut req);
        expected.truncate(req.offset as usize);
        assert_ne!(chunk.meta().pos, pos);
        let pos = chunk.meta().pos;
        assert_eq!(req.allocate_times, 1);
        assert_eq!(req.copy_on_write_times, 1);
        assert_eq!(req.pwrite_times, 1);
        assert_contents(&chunk, &expected, use_normal_fd);

        // Extend after truncation: previously present bytes in the gap become
        // logical zeros and must be reflected in both checksum levels.
        let mut req = UpdateReq {
            is_truncate: true,
            is_extend: true,
            offset: (FRAGMENT_SIZE + PAGE + 29) as u32,
            use_normal_fd,
            ..Default::default()
        };
        let chunk = update(&engine, id.as_bytes(), &mut req);
        expected.resize(req.offset as usize, 0);
        assert_eq!(chunk.meta().pos, pos);
        assert_eq!(req.pwrite_times, 1);
        assert_contents(&chunk, &expected, use_normal_fd);
    }
}
