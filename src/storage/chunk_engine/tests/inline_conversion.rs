mod common;

use chunk_engine::*;

const OLD_TAG: &[u8] = b"before-conversion";
const NEW_TAG: &[u8] = b"after-conversion";
const CHAIN_VER: u32 = 7;

fn new_engine() -> (tempfile::TempDir, Engine) {
    let dir = tempfile::tempdir().unwrap();
    let engine = Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap();
    (dir, engine)
}

fn seed(engine: &Engine, id: &[u8], data: &[u8], inline_chunk: bool) -> ChunkArc {
    engine
        .update(
            id,
            &mut UpdateReq {
                data: data.as_ptr() as u64,
                length: data.len() as u32,
                checksum: crc32c::crc32c(data),
                inline_chunk,
                chain_ver: CHAIN_VER,
                update_ver: 1,
                desired_tag: OLD_TAG,
                ..Default::default()
            },
        )
        .unwrap()
}

fn replacement(data: &[u8], inline_chunk: bool) -> UpdateReq {
    UpdateReq {
        data: data.as_ptr() as u64,
        length: data.len() as u32,
        checksum: crc32c::crc32c(data),
        inline_chunk,
        is_put: !inline_chunk,
        chain_ver: CHAIN_VER,
        update_ver: 2,
        expected_tag: OLD_TAG,
        desired_tag: NEW_TAG,
        ..Default::default()
    }
}

fn assert_data(chunk: &Chunk, expected: &[u8]) {
    assert_eq!(chunk.meta().len, expected.len() as u32);
    assert_eq!(chunk.meta().checksum, crc32c::crc32c(expected));
    if chunk.is_inline() {
        assert_eq!(
            chunk.meta().inline_data.as_ref().unwrap().as_ref(),
            expected
        );
    } else {
        let mut actual = vec![0; expected.len()];
        chunk.pread(&mut actual, 0, false).unwrap();
        assert_eq!(actual, expected);
    }
}

fn assert_committed_conversion(chunk: &Chunk, expected: &[u8], inline_chunk: bool) {
    assert_data(chunk, expected);
    assert_eq!(chunk.is_inline(), inline_chunk);
    assert_eq!(chunk.meta().chunk_ver, 2);
    assert_eq!(chunk.meta().chain_ver, CHAIN_VER);
    assert_eq!(chunk.meta().etag.as_slice(), NEW_TAG);
    assert!(!chunk.meta().uncommitted);
}

#[test]
fn cas_inline_conversion_preserves_old_readers_until_commit_and_release() {
    for old_inline in [true, false] {
        let (_dir, engine) = new_engine();
        let old_data = vec![0x31; if old_inline { 113 } else { 8192 }];
        let new_data = vec![0x72; if old_inline { 8192 } else { 29 }];
        let old_reader = seed(&engine, b"conversion", &old_data, old_inline);
        let old_meta = old_reader.meta().clone();
        let mut req = replacement(&new_data, !old_inline);

        let writing = engine.update_chunk(b"conversion", &mut req).unwrap();
        assert_eq!(req.out_commit_ver, 2);
        assert_eq!(req.out_chain_ver, CHAIN_VER);
        assert_eq!(req.out_etag, OLD_TAG);
        assert_eq!(req.out_checksum, crc32c::crc32c(&new_data));
        assert!(writing.meta().uncommitted);
        assert_data(&writing.chunk, &new_data);
        assert_eq!(
            engine.get(b"conversion").unwrap().unwrap().meta(),
            &old_meta
        );

        engine
            .persist_chunks(&[&writing], true, &mut Default::default())
            .unwrap();
        assert_eq!(
            engine.get(b"conversion").unwrap().unwrap().meta(),
            &old_meta
        );
        assert_eq!(engine.query_uncommitted_chunks(&[]).unwrap().len(), 1);
        let committed = engine.commit_chunk(writing, true).unwrap();
        assert_committed_conversion(&committed, &new_data, !old_inline);
        assert_committed_conversion(
            &engine.get(b"conversion").unwrap().unwrap(),
            &new_data,
            !old_inline,
        );
        assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());

        let before_retry = engine.used_size();
        let mut stale_retry = replacement(&old_data, old_inline);
        stale_retry.update_ver = 3;
        assert!(matches!(
            engine.update_chunk(b"conversion", &mut stale_retry),
            Err(Error::ChunkETagMismatch(_))
        ));
        assert_eq!(engine.used_size(), before_retry);
        assert_committed_conversion(
            &engine.get(b"conversion").unwrap().unwrap(),
            &new_data,
            !old_inline,
        );
        assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());

        assert_eq!(old_reader.meta(), &old_meta);
        assert_data(&old_reader, &old_data);
        if !old_inline {
            assert_eq!(engine.used_size().position_count, 1);
        }
        drop(old_reader);
        assert_eq!(engine.used_size().position_count, u64::from(old_inline));
    }
}

#[test]
fn cas_inline_conversions_can_commit_in_one_batch() {
    let (_dir, engine) = new_engine();
    let disk_data = vec![0x49; 8192];
    let inline_data = b"new inline value";
    let old_inline = seed(&engine, b"grow", b"old inline value", true);
    let old_disk = seed(&engine, b"shrink", &disk_data, false);
    let grow = engine
        .update_chunk(b"grow", &mut replacement(&disk_data, false))
        .unwrap();
    let shrink = engine
        .update_chunk(b"shrink", &mut replacement(inline_data, true))
        .unwrap();
    engine
        .persist_chunks(&[&grow, &shrink], true, &mut Default::default())
        .unwrap();
    engine
        .commit_chunks(vec![grow, shrink], true, &mut Default::default())
        .unwrap();

    assert_committed_conversion(&engine.get(b"grow").unwrap().unwrap(), &disk_data, false);
    assert_committed_conversion(&engine.get(b"shrink").unwrap().unwrap(), inline_data, true);
    assert_data(&old_inline, b"old inline value");
    assert_data(&old_disk, &disk_data);
    assert_eq!(engine.used_size().position_count, 2);
    drop(old_disk);
    assert_eq!(engine.used_size().position_count, 1);
    assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
}

#[test]
fn cas_inline_conversion_failures_preserve_metadata_data_and_allocations() {
    for old_inline in [true, false] {
        let (_dir, engine) = new_engine();
        // Keep a disk group available so a failed allocation can be checked for
        // complete release without conflating that with group preallocation.
        drop(
            engine
                .write(b"warmup", b"warmup", 0, crc32c::crc32c(b"warmup"))
                .unwrap(),
        );
        drop(engine.remove(b"warmup").unwrap());
        let old_data = b"unchanged committed value";
        let old = seed(&engine, b"conversion", old_data, old_inline);
        let old_meta = old.meta().clone();
        let before = engine.used_size();
        let new_data = vec![0x53; if old_inline { 8192 } else { 47 }];

        let mut stale = replacement(&new_data, !old_inline);
        stale.expected_tag = b"stale-tag";
        assert!(matches!(
            engine.update_chunk(b"conversion", &mut stale),
            Err(Error::ChunkETagMismatch(_))
        ));
        assert_eq!(
            engine.get(b"conversion").unwrap().unwrap().meta(),
            &old_meta
        );
        assert_eq!(engine.used_size(), before);
        assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());

        let mut corrupted = replacement(&new_data, !old_inline);
        corrupted.checksum ^= 1;
        assert!(matches!(
            engine.update_chunk(b"conversion", &mut corrupted),
            Err(Error::ChecksumMismatch(_))
        ));
        assert_eq!(
            engine.get(b"conversion").unwrap().unwrap().meta(),
            &old_meta
        );
        assert_data(&old, old_data);
        assert_eq!(engine.used_size(), before);
        assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
    }
}

#[test]
fn inline_conversions_reject_partial_writes_appends_and_truncates() {
    for old_inline in [true, false] {
        let (_dir, engine) = new_engine();
        let data = b"original chunk contents";
        let old = seed(&engine, b"conversion", data, old_inline);
        let old_meta = old.meta().clone();
        let before = engine.used_size();
        let mut requests = vec![];
        for offset in [1, data.len() as u32] {
            let mut req = replacement(b"partial", !old_inline);
            req.is_put = false;
            req.offset = offset;
            requests.push(req);
        }
        let mut truncate = replacement(&[], !old_inline);
        truncate.is_put = false;
        truncate.is_truncate = true;
        truncate.offset = 3;
        requests.push(truncate);
        if old_inline {
            // Even offset zero must explicitly request replacement when moving
            // an inline value into disk storage.
            let mut overwrite = replacement(b"partial", false);
            overwrite.is_put = false;
            requests.push(overwrite);
        }
        for mut req in requests {
            assert!(matches!(
                engine.update_chunk(b"conversion", &mut req),
                Err(Error::InvalidArg(_))
            ));
            assert_eq!(
                engine.get(b"conversion").unwrap().unwrap().meta(),
                &old_meta
            );
            assert_data(&old, data);
            assert_eq!(engine.used_size(), before);
            assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
        }
    }
}

#[test]
fn inline_to_disk_put_preserves_offset_and_empty_value_semantics() {
    for (offset, data) in [(7, b"replacement".as_slice()), (0, b"".as_slice())] {
        let (_dir, engine) = new_engine();
        let old = seed(
            &engine,
            b"conversion",
            b"discard all original content",
            true,
        );
        let mut req = replacement(data, false);
        req.offset = offset;
        let converted = engine.update(b"conversion", &mut req).unwrap();
        let mut expected = vec![0; offset as usize];
        expected.extend_from_slice(data);
        assert_committed_conversion(&converted, &expected, false);
        assert_data(&old, b"discard all original content");
    }
}

#[test]
fn disk_to_inline_put_still_rejects_offset_empty_and_truncate() {
    let (_dir, engine) = new_engine();
    let old = seed(&engine, b"conversion", b"original disk value", false);
    let old_meta = old.meta().clone();
    let before = engine.used_size();
    let mut offset = replacement(b"replacement", true);
    offset.offset = 1;
    let empty = replacement(&[], true);
    let mut truncate = replacement(b"replacement", true);
    truncate.is_truncate = true;
    for mut req in [offset, empty, truncate] {
        req.is_put = true;
        assert!(matches!(
            engine.update_chunk(b"conversion", &mut req),
            Err(Error::InvalidArg(_))
        ));
        assert_eq!(
            engine.get(b"conversion").unwrap().unwrap().meta(),
            &old_meta
        );
        assert_eq!(engine.used_size(), before);
        assert!(engine.query_uncommitted_chunks(&[]).unwrap().is_empty());
    }
}
