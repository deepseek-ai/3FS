mod common;

use chunk_engine::*;
use std::sync::Arc;

// Own the same raw Arc reference as a C++ read ChunkHolder.
struct RawChunk(*const Chunk);

impl From<ChunkArc> for RawChunk {
    fn from(chunk: ChunkArc) -> Self {
        Self(Arc::into_raw(chunk))
    }
}

impl Drop for RawChunk {
    fn drop(&mut self) {
        unsafe { drop(Arc::from_raw(self.0)) };
    }
}

impl RawChunk {
    fn strong_count(&self, engine: &Engine) -> usize {
        // self owns the raw strong reference throughout this query.
        unsafe { engine.raw_chunk_strong_count(self.0) }
    }

    fn downgrade(&self, engine: &Engine) -> Box<WeakChunk> {
        // self owns the raw strong reference throughout the downgrade.
        unsafe { engine.downgrade_raw_chunk(self.0) }
    }
}

fn open_engine(dir: &tempfile::TempDir) -> Engine {
    Engine::open(&EngineConfig {
        path: dir.path().into(),
        create: true,
        ..Default::default()
    })
    .unwrap()
}

fn write(engine: &Engine, id: &[u8], byte: u8) -> ChunkArc {
    let data = [byte; 8192];
    engine
        .update(
            id,
            &mut UpdateReq {
                data: data.as_ptr() as _,
                length: data.len() as _,
                checksum: crc32c::crc32c(&data),
                use_normal_fd: true,
                ..Default::default()
            },
        )
        .unwrap()
}

#[test]
fn raw_strong_count_tracks_arc_owners_without_changing_position_references() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let id = b"cached";
    let cached = RawChunk::from(write(&engine, id, 0x35));
    assert_eq!(
        unsafe { engine.raw_chunk_strong_count(std::ptr::null()) },
        0
    );
    assert_eq!(cached.strong_count(&engine), 2); // Metadata cache and raw owner.
    let used = engine.used_size();
    assert_eq!(used.position_rc, 1);

    let reader = engine.get(id).unwrap().unwrap();
    assert_eq!(Arc::as_ptr(&reader), cached.0);
    for _ in 0..3 {
        assert_eq!(cached.strong_count(&engine), 3);
        assert_eq!(Arc::strong_count(&reader), 3);
        assert_eq!(engine.used_size(), used);
    }
    drop(reader);
    assert_eq!(cached.strong_count(&engine), 2);
    engine.meta_cache.remove(id.as_slice());
    assert_eq!(cached.strong_count(&engine), 1);

    // Reloading creates another Chunk object at the same physical position.
    // It must not increase the old object's Arc count.
    let reloaded = engine.get(id).unwrap().unwrap();
    assert_ne!(Arc::as_ptr(&reloaded), cached.0);
    assert_eq!(cached.strong_count(&engine), 1);
    assert_eq!(engine.used_size().position_count, 1);
    assert_eq!(engine.used_size().position_rc, 2);
    drop(cached);
    assert_eq!(engine.used_size().position_rc, 1);
    let mut actual = [0; 8192];
    reloaded.pread(&mut actual, 0, true).unwrap();
    assert_eq!(actual, [0x35; 8192]);
}

#[test]
fn old_cached_arc_becomes_the_sole_owner_after_relocation_and_reader_release() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let id = b"relocated";
    let reader = write(&engine, id, 0x57);
    let old_pos = reader.meta().pos;
    let cached = RawChunk::from(reader.clone());
    assert_eq!(cached.strong_count(&engine), 3);

    let current = engine.move_chunk(id, Some(old_pos)).unwrap().unwrap();
    assert_ne!(current.meta().pos, old_pos);
    assert_eq!(cached.strong_count(&engine), 2);
    let mut actual = [0; 8192];
    reader.pread(&mut actual, 0, true).unwrap();
    assert_eq!(actual, [0x57; 8192]);
    drop(reader);
    assert_eq!(cached.strong_count(&engine), 1);
    assert_eq!(engine.used_size().position_count, 2);

    // Evicting the obsolete cache entry releases the old position naturally.
    drop(cached);
    assert_eq!(engine.used_size().position_count, 1);
    assert_eq!(engine.used_size().position_rc, 1);
    current.pread(&mut actual, 0, true).unwrap();
    assert_eq!(actual, [0x57; 8192]);
}

#[test]
fn weak_handle_compares_arc_identity_across_metadata_reloads() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let id = b"weak-reload";
    let reader = write(&engine, id, 0x35);
    let raw = RawChunk::from(reader.clone());
    let before = engine.used_size();
    let owners = Arc::strong_count(&reader);
    let identity = raw.downgrade(&engine);
    let empty = unsafe { engine.downgrade_raw_chunk(std::ptr::null()) };
    assert!(empty.expired());
    assert!(!empty.matches(&reader));
    assert!(!identity.expired());
    assert!(identity.matches(&engine.get(id).unwrap().unwrap()));
    assert_eq!(Arc::strong_count(&reader), owners);
    assert_eq!(engine.used_size(), before);
    drop(raw);

    engine.meta_cache.remove(id.as_slice());
    let reloaded = engine.get(id).unwrap().unwrap();
    assert_eq!(reader.meta().pos, reloaded.meta().pos);
    assert!(identity.matches(&reader));
    assert!(!identity.matches(&reloaded));
    drop(reader);
    assert!(identity.expired());
    assert!(!identity.matches(&reloaded));
    assert_eq!(engine.used_size().position_rc, 1);
}

#[test]
fn weak_handle_releases_moved_extents_with_the_last_reader() {
    let dir = tempfile::tempdir().unwrap();
    let engine = open_engine(&dir);
    let id = b"weak-relocation";
    let reader = write(&engine, id, 0x57);
    let identity = RawChunk::from(reader.clone()).downgrade(&engine);
    let current = engine
        .move_chunk(id, Some(reader.meta().pos))
        .unwrap()
        .unwrap();
    assert!(identity.matches(&reader));
    assert!(!identity.matches(&current));
    assert_eq!(engine.used_size().position_count, 2);
    drop(reader);
    assert!(identity.expired());
    assert_eq!(engine.used_size().position_count, 1);
    assert_eq!(engine.used_size().position_rc, 1);

    // The weak handle may also outlive the Engine and its allocator.
    drop(current);
    drop(engine);
    assert!(identity.expired());
}
