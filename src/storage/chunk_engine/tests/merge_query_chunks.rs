mod common;

use chunk_engine::*;

fn open(prefix_len: usize) -> (tempfile::TempDir, Engine) {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        prefix_len,
        ..Default::default()
    })
    .unwrap();
    (dir, engine)
}

fn put(engine: &Engine, id: &[u8]) {
    engine
        .update(
            id,
            &mut UpdateReq {
                data: id.as_ptr() as _,
                length: id.len() as _,
                checksum: crc32c::crc32c(id),
                inline_chunk: true,
                is_put: true,
                use_normal_fd: true,
                chain_ver: 7,
                ..Default::default()
            },
        )
        .unwrap();
}

fn ids(chunks: &[(Bytes, ChunkMeta)]) -> Vec<&[u8]> {
    chunks.iter().map(|(id, _)| id.as_slice()).collect()
}

#[test]
fn merge_uses_suffix_order_and_one_global_limit() {
    let (_dir_a, a) = open(2);
    let (_dir_b, b) = open(2);
    let (_dir_empty, empty) = open(2);
    // Prefix order intentionally disagrees with source and suffix order.
    for id in [
        b"z:\x80".as_slice(),
        b"z:\x80a\0",
        b"z:\x80c",
        b"z:\x81",
        b"z:\xff\0",
        b"z:\xff\xff",
        b"z:\x7fignored",
        b"y:\x80ignored",
        b"zz\x80ignored",
    ] {
        put(&a, id);
    }
    for id in [
        b"a:\x80\0".as_slice(),
        b"a:\x80a",
        b"a:\x80b",
        b"a:\x80\xff",
        b"a:\x81\0",
        b"a:\xff",
        b"a:\xff\0\0",
        b"a:\xff\xff",
        b"a:\x7fignored",
        b"b:\x80ignored",
    ] {
        put(&b, id);
    }
    let sources = [(&a, b"z:".as_slice()), (&empty, b"m:"), (&b, b"a:")];
    let expected: &[&[u8]] = &[
        b"z:\x80",
        b"a:\x80\0",
        b"a:\x80a",
        b"z:\x80a\0",
        b"a:\x80b",
        b"z:\x80c",
        b"a:\x80\xff",
        b"z:\x81",
        b"a:\x81\0",
        b"a:\xff",
        b"z:\xff\0",
        b"a:\xff\0\0",
    ];
    for limit in [0, 1, 2, 5, 12, 30, u64::MAX] {
        let result = Engine::merge_query_chunks(&sources, b"\x80", b"\xff\xff", limit).unwrap();
        assert_eq!(
            ids(&result),
            expected[..limit.min(expected.len() as u64) as usize]
        );
        for (id, meta) in &result {
            assert_eq!(meta.inline_data.as_deref(), Some(id.as_slice()));
            assert_eq!(meta.chain_ver, 7);
            assert_eq!(meta.checksum, crc32c::crc32c(id));
            assert_eq!(meta.etag.as_slice(), meta.checksum.to_le_bytes());
        }
    }

    let middle = Engine::merge_query_chunks(&sources, b"\x80a\0", b"\x81", 100).unwrap();
    assert_eq!(ids(&middle), &expected[3..7]);
    assert!(Engine::merge_query_chunks(&sources, b"\x82", b"\x83", 10)
        .unwrap()
        .is_empty());
}

#[test]
fn duplicate_suffixes_preserve_source_order_and_full_ids() {
    let (_dir_a, a) = open(1);
    let (_dir_b, b) = open(1);
    for id in [b"z\x80a".as_slice(), b"p\x80a"] {
        put(&a, id);
    }
    put(&b, b"a\x80a");
    // Multiple namespaces of one Engine and repeated sources are also valid streams.
    let sources = [(&a, b"z".as_slice()), (&b, b"a"), (&a, b"p"), (&a, b"z")];
    let expected: &[&[u8]] = &[b"z\x80a", b"a\x80a", b"p\x80a", b"z\x80a"];
    for limit in [1, 2, 3, 4, u64::MAX] {
        let result = Engine::merge_query_chunks(&sources, b"\x80a", b"\x80a\0", limit).unwrap();
        assert_eq!(ids(&result), expected[..limit.min(4) as usize]);
    }
    let reversed = [(&b, b"a".as_slice()), (&a, b"z")];
    let result = Engine::merge_query_chunks(&reversed, b"\x80", b"\x81", 10).unwrap();
    assert_eq!(ids(&result), [b"a\x80a", b"z\x80a"]);
}

#[test]
fn point_queries_exclude_the_endpoint_and_support_zero_prefix_len() {
    let (_dir_a, a) = open(0);
    let (_dir_b, b) = open(0);
    put(&a, b"\xffa");
    put(&a, b"\xffa\0");
    put(&b, b"\xffa");
    put(&b, b"\xffmissing\0");
    let sources = [(&a, b"".as_slice()), (&b, b"")];
    let result = Engine::merge_query_chunks(&sources, b"\xffa", b"\xffa\0", 100).unwrap();
    assert_eq!(ids(&result), [b"\xffa", b"\xffa"]);
    assert!(
        Engine::merge_query_chunks(&sources, b"\xffmissing", b"\xffmissing\0", 100)
            .unwrap()
            .is_empty()
    );
    assert_eq!(
        Engine::merge_query_chunks(&sources[..1], b"\xffa", b"\xffb", 100).unwrap(),
        a.query_chunks(b"\xffa", b"\xffb", 100).unwrap()
    );
}

#[test]
fn merge_preserves_query_metadata_and_access_overlays() {
    let (_dir_a, a) = open(1);
    let (_dir_b, b) = open(1);
    for (engine, chunk_ids) in [(&a, [b"z\x80a", b"z\x80c"]), (&b, [b"a\x80b", b"a\x80d"])] {
        for (index, id) in chunk_ids.iter().enumerate() {
            put(engine, id.as_slice());
            let mut batch = RocksDB::new_write_batch();
            engine.meta_store.update_access_timestamp_mut(
                id.as_slice(),
                AccessTimestamp::default(),
                AccessTimestamp::new(u32::MAX, index as u32),
                10 + index as u32,
                &mut batch,
            );
            engine.meta_store.write(batch, false).unwrap();
        }
    }
    let sources = [(&a, b"z".as_slice()), (&b, b"a")];
    let mut expected = a.query_chunks(b"z\x80", b"z\x81", 100).unwrap();
    expected.extend(b.query_chunks(b"a\x80", b"a\x81", 100).unwrap());
    expected.sort_by(|left, right| left.0[1..].cmp(&right.0[1..]));
    let result = Engine::merge_query_chunks(&sources, b"\x80", b"\x81", 100).unwrap();
    assert_eq!(result, expected);
    assert_eq!(
        result
            .iter()
            .map(|(_, meta)| meta.access_count)
            .collect::<Vec<_>>(),
        [10, 10, 11, 11]
    );
    assert!(result
        .iter()
        .all(|(_, meta)| meta.access_timestamp.primary_ts() == u32::MAX));
}

#[test]
fn merge_validates_all_sources_and_bounds_before_empty_results() {
    let (_dir_a, a) = open(1);
    let (_dir_b, b) = open(2);
    let valid = [(&a, b"p".as_slice())];
    for limit in [0, 1] {
        for (begin, end) in [
            (b"".as_slice(), b"\x81".as_slice()),
            (b"\x80".as_slice(), b"".as_slice()),
            (b"\x7f".as_slice(), b"\x81".as_slice()),
            (b"\x80".as_slice(), b"\x7f".as_slice()),
            (b"\x7f".as_slice(), b"\x7f".as_slice()),
        ] {
            for sources in [&valid[..], &[][..]] {
                assert!(matches!(
                    Engine::merge_query_chunks(sources, begin, end, limit),
                    Err(Error::InvalidArg(_))
                ));
            }
        }
        for sources in [
            vec![(&a, b"p".as_slice()), (&a, b"")],
            vec![(&a, b"p".as_slice()), (&a, b"pp")],
            vec![(&a, b"p".as_slice()), (&b, b"pp")],
        ] {
            for (begin, end) in [(b"\x80", b"\x81"), (b"\x81", b"\x80")] {
                assert!(matches!(
                    Engine::merge_query_chunks(&sources, begin, end, limit),
                    Err(Error::InvalidArg(_))
                ));
            }
        }
    }
    for (begin, end, limit) in [
        (b"\x80", b"\x80", 10),
        (b"\x81", b"\x80", 10),
        (b"\x80", b"\x81", 0),
    ] {
        assert!(Engine::merge_query_chunks(&valid, begin, end, limit)
            .unwrap()
            .is_empty());
    }
    assert!(Engine::merge_query_chunks(&[], b"\x80", b"\x81", u64::MAX)
        .unwrap()
        .is_empty());
}

#[test]
fn merge_decodes_only_selected_metadata_and_propagates_errors() {
    let (_dir_a, a) = open(1);
    let (_dir_b, b) = open(1);
    put(&a, b"z\x80a");
    put(&a, b"z\x80b");
    let mut batch = RocksDB::new_write_batch();
    batch.put(MetaKey::chunk_meta_key(b"a\x80c", 1), []);
    b.meta_store.write(batch, false).unwrap();
    let sources = [(&b, b"a".as_slice()), (&a, b"z")];
    let result = Engine::merge_query_chunks(&sources, b"\x80", b"\x81", 2).unwrap();
    assert_eq!(ids(&result), [b"z\x80a", b"z\x80b"]);
    assert!(matches!(
        Engine::merge_query_chunks(&sources, b"\x80", b"\x81", 3),
        Err(Error::SerializationError(_))
    ));
}
