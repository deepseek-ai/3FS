mod common;

use chunk_engine::{
    Bytes, Engine, EngineConfig, Error, SyncChunkBoundary, SyncChunkMeta, SyncChunkPage, UpdateReq,
    WritingChunk,
};
use std::collections::{BTreeMap, BTreeSet};

struct Fixture {
    engine: Engine,
    _dir: tempfile::TempDir,
}

impl Fixture {
    fn new(prefix_len: usize) -> Self {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len,
            ..Default::default()
        })
        .unwrap();
        Self { engine, _dir: dir }
    }
}

fn full_id(prefix: &[u8], id: &[u8]) -> Vec<u8> {
    [prefix, id].concat()
}

fn boundary(id: &[u8]) -> SyncChunkBoundary {
    SyncChunkBoundary::ChunkId(id.into())
}

fn persist_inline(engine: &Engine, prefix: &[u8], id: &[u8], version: u32) -> WritingChunk {
    let data = version.to_le_bytes();
    let chunk = engine
        .update_chunk(
            &full_id(prefix, id),
            &mut UpdateReq {
                inline_chunk: true,
                is_syncing: true,
                chain_ver: version * 10,
                update_ver: version,
                length: data.len() as u32,
                data: data.as_ptr() as u64,
                without_checksum: true,
                ..Default::default()
            },
        )
        .unwrap();
    engine
        .persist_chunks(&[&chunk], false, &mut Default::default())
        .unwrap();
    chunk
}

fn commit_inline(engine: &Engine, prefix: &[u8], id: &[u8], version: u32) -> SyncChunkMeta {
    let writing = persist_inline(engine, prefix, id, version);
    let chunk = engine.commit_chunk(writing, false).unwrap();
    SyncChunkMeta::from(chunk.meta())
}

fn persist_remove(engine: &Engine, prefix: &[u8], id: &[u8]) -> WritingChunk {
    let chunk = engine
        .update_chunk(
            &full_id(prefix, id),
            &mut UpdateReq {
                is_remove: true,
                chain_ver: 10_000,
                ..Default::default()
            },
        )
        .unwrap();
    engine
        .persist_chunks(&[&chunk], false, &mut Default::default())
        .unwrap();
    chunk
}

fn ids(page: &SyncChunkPage) -> Vec<Vec<u8>> {
    page.entries.iter().map(|(id, _)| id.to_vec()).collect()
}

fn expected_storage_id(id: &[u8]) -> Vec<u8> {
    if id.first().is_some_and(|marker| *marker >= 0x80) {
        let mut encoded = id.to_vec();
        encoded[0] -= 0x80;
        encoded
    } else {
        id.iter().map(|byte| !byte).collect()
    }
}

fn assert_page_interval(
    page: &SyncChunkPage,
    begin: &SyncChunkBoundary,
    upper: &SyncChunkBoundary,
) {
    assert!(begin <= &page.covered_end);
    assert!(&page.covered_end <= upper);
    assert_eq!(page.reached_upper_bound, &page.covered_end == upper);
    if !page.reached_upper_bound {
        assert!(begin < &page.covered_end);
    }
    for (id, _) in &page.entries {
        let position = boundary(id);
        assert!(begin <= &position);
        assert!(position < page.covered_end);
    }
    for pair in page.entries.windows(2) {
        // Check the documented storage order independently of Boundary::cmp.
        assert!(expected_storage_id(&pair[0].0) < expected_storage_id(&pair[1].0));
    }
}

fn scan(
    engine: &Engine,
    prefix: &[u8],
    mut begin: SyncChunkBoundary,
    upper: &SyncChunkBoundary,
    max_committed: u64,
) -> Vec<(Bytes, SyncChunkMeta)> {
    let mut entries = Vec::new();
    let mut seen = BTreeSet::new();
    for _ in 0..100 {
        let page = engine
            .query_sync_chunk_page(prefix, &begin, upper, max_committed)
            .unwrap();
        assert_page_interval(&page, &begin, upper);
        for (id, _) in &page.entries {
            assert!(seen.insert(id.clone()), "duplicate chunk ID {id:?}");
        }
        entries.extend(page.entries);
        if page.reached_upper_bound {
            return entries;
        }
        begin = page.covered_end;
    }
    panic!("scan failed to reach its upper bound");
}

fn all_projected(engine: &Engine, prefix: &[u8]) -> BTreeMap<Bytes, SyncChunkMeta> {
    engine
        .query_all_chunks(prefix)
        .unwrap()
        .into_iter()
        .map(|(id, meta)| (id[prefix.len()..].into(), SyncChunkMeta::from(&meta)))
        .collect()
}

#[test]
fn empty_ranges_empty_prefix_and_invalid_requests() {
    let fixture = Fixture::new(1);
    let engine = &fixture.engine;
    let prefix = &[0xff];
    let empty = engine
        .query_sync_chunk_page(
            prefix,
            &SyncChunkBoundary::Start,
            &SyncChunkBoundary::End,
            1,
        )
        .unwrap();
    assert!(empty.entries.is_empty());
    assert_eq!(empty.covered_end, SyncChunkBoundary::End);
    assert!(empty.reached_upper_bound);

    for position in [
        SyncChunkBoundary::Start,
        boundary(&[]),
        boundary(&[0x00, 0xff]),
        SyncChunkBoundary::End,
    ] {
        let empty = engine
            .query_sync_chunk_page(prefix, &position, &position, 1)
            .unwrap();
        assert!(empty.entries.is_empty());
        assert_eq!(empty.covered_end, position);
        assert!(empty.reached_upper_bound);
    }

    for (request_prefix, begin, upper, max) in [
        (
            prefix.as_slice(),
            SyncChunkBoundary::Start,
            SyncChunkBoundary::End,
            0,
        ),
        (
            prefix.as_slice(),
            SyncChunkBoundary::End,
            SyncChunkBoundary::End,
            0,
        ),
        (
            prefix.as_slice(),
            SyncChunkBoundary::End,
            SyncChunkBoundary::Start,
            1,
        ),
        (prefix.as_slice(), boundary(b"a"), boundary(b"z"), 1),
        (&[][..], SyncChunkBoundary::Start, SyncChunkBoundary::End, 1),
        (
            &[0xff, 0x00][..],
            SyncChunkBoundary::Start,
            SyncChunkBoundary::End,
            1,
        ),
    ] {
        assert!(matches!(
            engine.query_sync_chunk_page(request_prefix, &begin, &upper, max),
            Err(Error::InvalidArg(_))
        ));
    }
}

#[test]
fn static_pagination_matches_query_all_projection_without_duplicates() {
    let fixture = Fixture::new(1);
    let engine = &fixture.engine;
    let prefix = b"p";
    for (version, id) in [b"z", b"v", b"r", b"n", b"j", b"f", b"b"]
        .iter()
        .enumerate()
    {
        commit_inline(engine, prefix, *id, version as u32 + 1);
    }
    let writing = [
        persist_inline(engine, prefix, b"y", 20),
        persist_inline(engine, prefix, b"n", 21),
        persist_inline(engine, prefix, b"a", 22),
        persist_remove(engine, prefix, b"j"),
    ];
    let expected = all_projected(engine, prefix);
    assert_eq!(expected.len(), 9);
    for max_committed in [1, 2, 3, 7, 8, u64::MAX] {
        let entries = scan(
            engine,
            prefix,
            SyncChunkBoundary::Start,
            &SyncChunkBoundary::End,
            max_committed,
        );
        assert_eq!(entries.len(), expected.len());
        assert_eq!(entries.into_iter().collect::<BTreeMap<_, _>>(), expected);
    }
    drop(writing);
}

#[test]
fn writing_only_override_and_aborted_deletion_preserve_sync_fields() {
    let fixture = Fixture::new(1);
    let engine = &fixture.engine;
    let prefix = b"p";
    let original = commit_inline(engine, prefix, b"m", 2);
    commit_inline(engine, prefix, b"b", 3);
    let writing_only = persist_inline(engine, prefix, b"z", 11);
    let overwrite = persist_inline(engine, prefix, b"m", 12);
    let remove_existing = persist_remove(engine, prefix, b"b");
    let remove_absent = persist_remove(engine, prefix, b"a");
    let expected = BTreeMap::from([
        (
            Bytes::from(b"z".as_slice()),
            SyncChunkMeta::from(writing_only.meta()),
        ),
        (
            Bytes::from(b"m".as_slice()),
            SyncChunkMeta::from(overwrite.meta()),
        ),
        (
            Bytes::from(b"b".as_slice()),
            SyncChunkMeta::from(remove_existing.meta()),
        ),
        (
            Bytes::from(b"a".as_slice()),
            SyncChunkMeta::from(remove_absent.meta()),
        ),
    ]);
    assert_ne!(expected[b"m".as_slice()], original);
    drop(writing_only);
    drop(remove_existing);
    drop(remove_absent);
    {
        let list = engine.writing_list.get(prefix.as_slice()).unwrap();
        assert!(list[full_id(prefix, b"z").as_slice()].abort);
        for id in [b"b", b"a"] {
            let holder = &list[full_id(prefix, id).as_slice()];
            assert!(holder.abort);
            assert!(holder.is_remove);
        }
    }

    let page = engine
        .query_sync_chunk_page(
            prefix,
            &SyncChunkBoundary::Start,
            &SyncChunkBoundary::End,
            2,
        )
        .unwrap();
    assert!(page.reached_upper_bound);
    assert_eq!(
        page.entries.len(),
        4,
        "writing entries may exceed the committed limit"
    );
    assert!(page.entries.iter().all(|(_, meta)| meta.uncommitted));
    assert_eq!(
        page.entries.into_iter().collect::<BTreeMap<_, _>>(),
        expected
    );
    assert!(engine.get(&full_id(prefix, b"b")).unwrap().is_some());
    assert!(engine.get(&full_id(prefix, b"a")).unwrap().is_none());
    drop(overwrite);
}

#[test]
fn writing_before_at_and_after_boundary_belongs_to_exactly_one_page() {
    let fixture = Fixture::new(1);
    let engine = &fixture.engine;
    let prefix = b"p";
    for id in [b"z", b"m", b"b"] {
        commit_inline(engine, prefix, id, 1);
    }
    let writing = [
        persist_inline(engine, prefix, b"z", 2),
        persist_inline(engine, prefix, b"y", 3),
        persist_inline(engine, prefix, b"m", 4),
        persist_inline(engine, prefix, b"c", 5),
        persist_inline(engine, prefix, b"a", 6),
    ];
    let first = engine
        .query_sync_chunk_page(
            prefix,
            &SyncChunkBoundary::Start,
            &SyncChunkBoundary::End,
            1,
        )
        .unwrap();
    assert_eq!(first.covered_end, boundary(b"m"));
    assert!(!first.reached_upper_bound);
    assert_eq!(ids(&first), vec![b"z".to_vec(), b"y".to_vec()]);

    let second = engine
        .query_sync_chunk_page(prefix, &first.covered_end, &SyncChunkBoundary::End, 1)
        .unwrap();
    assert_eq!(second.covered_end, boundary(b"b"));
    assert_eq!(ids(&second), vec![b"m".to_vec(), b"c".to_vec()]);
    assert_eq!(second.entries[0].1, SyncChunkMeta::from(writing[2].meta()));

    let last = engine
        .query_sync_chunk_page(prefix, &second.covered_end, &SyncChunkBoundary::End, 1)
        .unwrap();
    assert_eq!(last.covered_end, SyncChunkBoundary::End);
    assert!(last.reached_upper_bound);
    assert_eq!(ids(&last), vec![b"b".to_vec(), b"a".to_vec()]);
    drop(writing);
}

#[test]
fn committed_eof_includes_writing_tail_and_entire_writing_only_range() {
    let fixture = Fixture::new(1);
    let engine = &fixture.engine;
    let prefix = b"p";
    let writing = [
        persist_inline(engine, prefix, b"z", 1),
        persist_inline(engine, prefix, b"m", 2),
        persist_inline(engine, prefix, b"a", 3),
    ];
    let first = engine
        .query_sync_chunk_page(prefix, &SyncChunkBoundary::Start, &boundary(b"m"), 1)
        .unwrap();
    assert!(first.reached_upper_bound);
    assert_eq!(first.covered_end, boundary(b"m"));
    assert_eq!(ids(&first), vec![b"z".to_vec()]);
    let tail = engine
        .query_sync_chunk_page(prefix, &first.covered_end, &SyncChunkBoundary::End, 1)
        .unwrap();
    assert!(tail.reached_upper_bound);
    assert_eq!(tail.covered_end, SyncChunkBoundary::End);
    assert_eq!(ids(&tail), vec![b"m".to_vec(), b"a".to_vec()]);

    let other_prefix = b"q";
    commit_inline(engine, other_prefix, b"z", 1);
    let trailing = persist_inline(engine, other_prefix, b"a", 2);
    let page = engine
        .query_sync_chunk_page(
            other_prefix,
            &SyncChunkBoundary::Start,
            &SyncChunkBoundary::End,
            1,
        )
        .unwrap();
    assert!(page.reached_upper_bound);
    assert_eq!(ids(&page), vec![b"z".to_vec(), b"a".to_vec()]);
    drop(trailing);
    drop(writing);
}

#[test]
fn deleted_boundary_key_remains_a_valid_inclusive_cursor() {
    let fixture = Fixture::new(0);
    let engine = &fixture.engine;
    for id in [b"z", b"m", b"b"] {
        commit_inline(engine, &[], id, 1);
    }
    let first = engine
        .query_sync_chunk_page(&[], &SyncChunkBoundary::Start, &SyncChunkBoundary::End, 1)
        .unwrap();
    assert_eq!(first.covered_end, boundary(b"m"));
    let remove = persist_remove(engine, &[], b"m");
    engine.commit_chunk(remove, false).unwrap();
    assert!(engine.get(b"m").unwrap().is_none());

    let next = engine
        .query_sync_chunk_page(&[], &first.covered_end, &SyncChunkBoundary::End, 1)
        .unwrap();
    assert_page_interval(&next, &first.covered_end, &SyncChunkBoundary::End);
    assert!(next.reached_upper_bound);
    assert_eq!(ids(&next), vec![b"b".to_vec()]);
}

#[test]
fn fresh_calls_see_updates_in_unread_range_and_retries_can_change_boundary() {
    let fixture = Fixture::new(1);
    let engine = &fixture.engine;
    let prefix = b"p";
    for id in [b"z", b"m", b"b"] {
        commit_inline(engine, prefix, id, 1);
    }
    let first = engine
        .query_sync_chunk_page(
            prefix,
            &SyncChunkBoundary::Start,
            &SyncChunkBoundary::End,
            1,
        )
        .unwrap();
    assert_eq!(first.covered_end, boundary(b"m"));

    // A later insertion into the covered interval changes a retry's boundary.
    // The caller resuming its original cursor continues with the unread range.
    commit_inline(engine, prefix, b"y", 1);
    commit_inline(engine, prefix, b"l", 1);
    let updated = commit_inline(engine, prefix, b"b", 2);
    let writing = [
        persist_inline(engine, prefix, b"q", 3),
        persist_inline(engine, prefix, b"c", 4),
    ];
    let retry = engine
        .query_sync_chunk_page(
            prefix,
            &SyncChunkBoundary::Start,
            &SyncChunkBoundary::End,
            1,
        )
        .unwrap();
    assert_eq!(retry.covered_end, boundary(b"y"));
    assert_ne!(retry.covered_end, first.covered_end);

    let remaining = scan(
        engine,
        prefix,
        first.covered_end,
        &SyncChunkBoundary::End,
        1,
    );
    assert_eq!(
        remaining
            .iter()
            .map(|(id, _)| id.as_slice())
            .collect::<Vec<_>>(),
        vec![b"m".as_slice(), b"l", b"c", b"b"]
    );
    assert_eq!(remaining[2].1, SyncChunkMeta::from(writing[1].meta()));
    assert_eq!(remaining[3].1, updated);
    drop(writing);
}

#[test]
fn logical_boundaries_reuse_across_replicas_and_source_subpages() {
    let target = Fixture::new(1);
    let source = Fixture::new(2);
    let target_prefix = &[0x00];
    let source_prefix = &[0xff, 0x00];
    for id in [b"z", b"t", b"m", b"b"] {
        commit_inline(&target.engine, target_prefix, id, 1);
    }
    for id in b"zyxwvutsqpnmlcba" {
        commit_inline(&source.engine, source_prefix, &[*id], 1);
    }
    let writing = [
        persist_inline(&source.engine, source_prefix, b"r", 2),
        persist_inline(&source.engine, source_prefix, b"m", 3),
    ];
    let mut begin = SyncChunkBoundary::Start;
    let mut source_entries = Vec::new();
    let mut outer_pages = 0;
    loop {
        let target_page = target
            .engine
            .query_sync_chunk_page(target_prefix, &begin, &SyncChunkBoundary::End, 2)
            .unwrap();
        assert_page_interval(&target_page, &begin, &SyncChunkBoundary::End);
        let entries = scan(
            &source.engine,
            source_prefix,
            begin,
            &target_page.covered_end,
            1,
        );
        assert!(entries.len() > 2, "source range needs multiple subpages");
        source_entries.extend(entries);
        outer_pages += 1;
        if target_page.reached_upper_bound {
            break;
        }
        begin = target_page.covered_end;
        assert!(outer_pages < 10);
    }
    assert_eq!(outer_pages, 2);
    let expected = all_projected(&source.engine, source_prefix);
    assert_eq!(source_entries.len(), expected.len());
    assert_eq!(
        source_entries.into_iter().collect::<BTreeMap<_, _>>(),
        expected
    );
    drop(writing);
}

#[test]
fn binary_variable_ids_follow_storage_order_and_prefixes_are_isolated() {
    let fixture = Fixture::new(2);
    let engine = &fixture.engine;
    let prefix = &[0x00, 0xff];
    let expected_ids: &[&[u8]] = &[
        &[],
        &[0x80],
        &[0x80, 0x00],
        &[0x80; 64],
        &[0x80, 0xff],
        &[0x81],
        &[0xff],
        &[0xff, 0x00],
        &[0xff, 0xff],
        &[0x7f],
        &[0x7f, 0xff],
        &[0x7f, 0x00],
        &[0x00],
        &[0x00, 0xff],
        &[0x00, 0x00],
    ];
    let mut writing = Vec::new();
    for (index, id) in expected_ids.iter().enumerate() {
        if index % 3 == 2 {
            writing.push(persist_inline(engine, prefix, id, index as u32 + 1));
        } else {
            commit_inline(engine, prefix, id, index as u32 + 1);
        }
    }
    for other_prefix in [&[0xff, 0x00], &[0x00, 0x00]] {
        commit_inline(engine, other_prefix, &[], 42);
        commit_inline(engine, other_prefix, b"foreign", 43);
        writing.push(persist_inline(engine, other_prefix, &[0x00, 0xff], 44));
    }
    let entries = scan(
        engine,
        prefix,
        SyncChunkBoundary::Start,
        &SyncChunkBoundary::End,
        1,
    );
    assert_eq!(
        entries
            .iter()
            .map(|(id, _)| id.as_slice())
            .collect::<Vec<_>>(),
        expected_ids
    );
    assert_eq!(
        entries.into_iter().collect::<BTreeMap<_, _>>(),
        all_projected(engine, prefix)
    );

    let before_empty_id = engine
        .query_sync_chunk_page(prefix, &SyncChunkBoundary::Start, &boundary(&[]), 1)
        .unwrap();
    assert!(before_empty_id.entries.is_empty());
    assert_eq!(before_empty_id.covered_end, boundary(&[]));
    assert!(before_empty_id.reached_upper_bound);
    let empty_id_page = engine
        .query_sync_chunk_page(prefix, &boundary(&[]), &boundary(&[0x80]), 1)
        .unwrap();
    assert_eq!(ids(&empty_id_page), vec![Vec::<u8>::new()]);
    assert!(empty_id_page.reached_upper_bound);
    drop(writing);
}

#[test]
fn mixed_region_pages_reuse_cursors_across_namespaces_with_writing_overrides() {
    let target = Fixture::new(1);
    let source = Fixture::new(2);
    let target_prefix = &[0x80];
    let source_prefix = &[0xff, 0x80];
    let source_ids: &[&[u8]] = &[
        &[0x80],
        &[0x80, 0],
        &[0x80, 0, 0],
        &[0x80, 0xff],
        &[0x81],
        &[0x81, 0],
        &[0xff],
        &[0xff, 0xff],
        &[0x7f],
        &[0x7f, 0xff],
        &[0x7f, 0],
        b"a",
    ];
    for (index, id) in source_ids.iter().enumerate() {
        commit_inline(&source.engine, source_prefix, id, index as u32 + 1);
        if index % 3 == 0 {
            commit_inline(&target.engine, target_prefix, id, index as u32 + 1);
        }
    }
    let writing = [
        persist_inline(&source.engine, source_prefix, &[0x80, 0], 40),
        persist_inline(&source.engine, source_prefix, &[0x81, 1], 41),
        persist_remove(&source.engine, source_prefix, &[0x7f, 0xff]),
        persist_inline(&source.engine, source_prefix, b"z", 42),
    ];
    let expected = all_projected(&source.engine, source_prefix);
    let mut begin = SyncChunkBoundary::Start;
    let mut actual = Vec::new();
    loop {
        let target_page = target
            .engine
            .query_sync_chunk_page(target_prefix, &begin, &SyncChunkBoundary::End, 1)
            .unwrap();
        assert_page_interval(&target_page, &begin, &SyncChunkBoundary::End);
        actual.extend(scan(
            &source.engine,
            source_prefix,
            begin,
            &target_page.covered_end,
            1,
        ));
        if target_page.reached_upper_bound {
            break;
        }
        begin = target_page.covered_end;
    }
    assert_eq!(actual.len(), expected.len());
    assert!(actual
        .windows(2)
        .all(|pair| { expected_storage_id(&pair[0].0) < expected_storage_id(&pair[1].0) }));
    assert_eq!(actual.into_iter().collect::<BTreeMap<_, _>>(), expected);
    drop(writing);
}
