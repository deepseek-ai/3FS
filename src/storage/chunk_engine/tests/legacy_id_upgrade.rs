use chunk_engine::*;
use derse::Serialize;
use std::{collections::BTreeMap, path::Path, process::Command};

const DIAGNOSTIC_PREFIX: &str = "chunk_engine: refusing legacy ID upgrade:";
const CHILD_DB_PATH: &str = "CHUNK_ENGINE_LEGACY_GUARD_DB_PATH";
const CHILD_PREFIX_LEN: &str = "CHUNK_ENGINE_LEGACY_GUARD_PREFIX_LEN";

fn config(path: &Path, prefix_len: usize) -> MetaStoreConfig {
    MetaStoreConfig {
        rocksdb: RocksDBConfig {
            path: path.into(),
            create: false,
            ..Default::default()
        },
        prefix_len,
    }
}

fn legacy_db(path: &Path, prefix_len: usize, version: u8) -> RocksDB {
    let mut db_config = config(path, prefix_len).rocksdb;
    db_config.create = true;
    let db = RocksDB::open::<MetaMergeOp>(&db_config).unwrap();
    let mut batch = RocksDB::new_write_batch();
    // Old zero-prefix databases could omit both configuration and version keys.
    if prefix_len != 0 {
        batch.put(
            MetaKey::used_size_prefix_len_key(),
            (prefix_len as u32).to_le_bytes(),
        );
    }
    if version != 0 {
        batch.put(MetaKey::version_key(), [version]);
    }
    db.write(batch, true).unwrap();
    db
}

fn legacy_access_key(id: &[u8]) -> Vec<u8> {
    let mut key = MetaKey::v3_chunk_meta_key(id).as_ref().to_vec();
    key[0] = MetaKey::ACCESS_TIMESTAMP_KEY_PREFIX;
    key
}

fn put_legacy_chunk(db: &RocksDB, id: &[u8], prefix_len: usize) {
    let meta = ChunkMeta {
        timestamp: 42,
        checksum: 123,
        etag: ETag::from(b"original legacy etag".as_slice()),
        ..Default::default()
    };
    let serialized = meta.serialize::<derse::DownwardBytes>().unwrap();
    let mut batch = RocksDB::new_write_batch();
    batch.put(MetaKey::v3_chunk_meta_key(id), serialized.as_ref());
    if id.len() > prefix_len {
        batch.put(
            MetaKey::timestamp_key(meta.timestamp, id, prefix_len),
            serialized.as_ref(),
        );
    }
    batch.put(legacy_access_key(id), [0u8; 12]);
    db.write(batch, true).unwrap();
}

fn records(db: &RocksDB) -> BTreeMap<Vec<u8>, Vec<u8>> {
    let mut result = BTreeMap::new();
    db.new_iterator()
        .iterate([], |key, value| {
            result.insert(key.to_vec(), value.to_vec());
            Ok(())
        })
        .unwrap();
    result
}

fn assert_rejected_without_writes(
    path: &Path,
    prefix_len: usize,
    expected: &BTreeMap<Vec<u8>, Vec<u8>>,
) {
    let cfg = config(path, prefix_len);
    let error = MetaStore::open(&cfg)
        .err()
        .expect("unsafe legacy IDs must reject open");
    assert!(matches!(error, Error::MetaError(_)), "{error:?}");
    let db = RocksDB::open::<MetaMergeOp>(&cfg.rocksdb).unwrap();
    // Comparing every record checks the version/config keys, timestamp index,
    // serialized ETag, access data and absence of newly created backfill entries.
    assert_eq!(records(&db), *expected);
}

#[test]
fn safe_legacy_ids_allow_high_namespace_and_suffix_bytes() {
    for prefix_len in [0, 2] {
        let dir = tempfile::tempdir().unwrap();
        let db = legacy_db(
            dir.path(),
            prefix_len,
            MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL,
        );
        let prefixes: Vec<Vec<u8>> = if prefix_len == 0 {
            vec![vec![]]
        } else {
            // The final namespace is all-ff when encoded; advancing beyond it
            // must end this metadata family without overflowing or looping.
            vec![vec![0xff, 0x80], vec![0xfe, 0x00], vec![0x00, 0x00]]
        };
        let mut ids = Vec::new();
        for prefix in prefixes {
            ids.push(prefix.clone()); // no mode byte is legal
            for marker in [0x00, 0x7f] {
                ids.push([prefix.as_slice(), &[marker, 0xff, 0x80, 0x00, 0xff]].concat());
            }
        }
        for id in &ids {
            put_legacy_chunk(&db, id, prefix_len);
        }
        drop(db);

        let store = MetaStore::open(&config(dir.path(), prefix_len)).unwrap();
        assert_eq!(store.get_version().unwrap(), MetaStore::LATEST_VERSION);
        for id in ids {
            let meta = store.get_chunk_meta(&id).unwrap().unwrap();
            assert_eq!(meta.checksum, 123);
            assert_eq!(meta.etag.as_slice(), b"original legacy etag");
        }
    }
}

#[test]
fn unsafe_legacy_markers_are_rejected_before_any_version_migration_writes() {
    for version in 0..=MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL {
        for prefix in [b"".as_slice(), &[0xff, 0x80]] {
            for marker in [0x80, 0xff] {
                let dir = tempfile::tempdir().unwrap();
                let db = legacy_db(dir.path(), prefix.len(), version);
                let safe = [prefix, &[0x7f, 0xff, 0x80]].concat();
                let unsafe_id = [prefix, &[marker, 0x00, 0xff]].concat();
                put_legacy_chunk(&db, &safe, prefix.len());
                put_legacy_chunk(&db, &unsafe_id, prefix.len());
                let before = records(&db);
                drop(db);
                assert_rejected_without_writes(dir.path(), prefix.len(), &before);
            }
        }
    }
}

#[test]
fn namespace_skipping_finds_later_unsafe_markers_and_handles_carries() {
    for unsafe_prefix in [[0xfd, 0xff], [0x00, 0x00]] {
        let dir = tempfile::tempdir().unwrap();
        let db = legacy_db(dir.path(), 2, MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL);
        for prefix in [[0xff, 0xff], [0xfe, 0x00], [0x00, 0x01]] {
            for suffix in [0x00, 0x80, 0xff] {
                put_legacy_chunk(&db, &[prefix.as_slice(), &[0x7f, suffix]].concat(), 2);
            }
        }
        // Encoded namespaces 01ff -> 0200 need a carry. Encoded ffff is the
        // last namespace: its unsafe entries still need to be examined.
        put_legacy_chunk(&db, &[unsafe_prefix.as_slice(), &[0x80, 0xff]].concat(), 2);
        let before = records(&db);
        drop(db);
        assert_rejected_without_writes(dir.path(), 2, &before);
    }
}

#[test]
fn orphaned_legacy_access_records_also_block_upgrade() {
    for prefix in [b"".as_slice(), &[0x80, 0xff]] {
        let dir = tempfile::tempdir().unwrap();
        let db = legacy_db(
            dir.path(),
            prefix.len(),
            MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL,
        );
        put_legacy_chunk(&db, &[prefix, &[0x7f, 0xff]].concat(), prefix.len());
        let unsafe_id = [prefix, &[0x80, 0x00, 0xff]].concat();
        db.put(legacy_access_key(&unsafe_id), [0u8; 12], true)
            .unwrap();
        let before = records(&db);
        drop(db);
        assert_rejected_without_writes(dir.path(), prefix.len(), &before);
    }
}

#[test]
fn short_keys_do_not_hide_unsafe_descendants() {
    for family in [
        MetaKey::CHUNK_META_KEY_PREFIX,
        MetaKey::ACCESS_TIMESTAMP_KEY_PREFIX,
    ] {
        for namespace in [[0xff, 0xff], [0x00, 0x00]] {
            let dir = tempfile::tempdir().unwrap();
            let db = legacy_db(dir.path(), 2, MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL);
            let unsafe_id = [namespace.as_slice(), &[0x80, 0xff]].concat();
            for id in [b"".as_slice(), &namespace[..1], &namespace, &unsafe_id] {
                let mut key = MetaKey::v3_chunk_meta_key(id).as_ref().to_vec();
                key[0] = family;
                db.put(key, b"guard must inspect keys before values", false)
                    .unwrap();
            }
            let before = records(&db);
            drop(db);
            assert_rejected_without_writes(dir.path(), 2, &before);
        }
    }
}

#[test]
fn legacy_upgrade_rejection_subprocess() {
    let Some(path) = std::env::var_os(CHILD_DB_PATH) else {
        return;
    };
    let prefix_len = std::env::var(CHILD_PREFIX_LEN).unwrap().parse().unwrap();
    let subscriber = tracing_subscriber::fmt()
        .with_max_level(tracing::Level::ERROR)
        .with_ansi(false)
        .without_time()
        .with_target(false)
        .with_writer(std::io::stdout)
        .finish();
    tracing::subscriber::with_default(subscriber, || {
        let error = MetaStore::open(&config(Path::new(&path), prefix_len))
            .err()
            .expect("child upgrade must reject unsafe legacy IDs");
        assert!(matches!(error, Error::MetaError(_)), "{error:?}");
    });
}

#[test]
fn diagnostics_print_at_most_ten_records_shared_between_key_families() {
    let dir = tempfile::tempdir().unwrap();
    let db = legacy_db(dir.path(), 2, MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL);
    let mut expected = BTreeMap::new();
    for suffix in 0..3u8 {
        let id = [0x80, 0xff, 0x80, suffix];
        let key = MetaKey::v3_chunk_meta_key(&id).as_ref().to_vec();
        // The guard only needs keys: it must diagnose them before decoding
        // malformed metadata values, rather than fail on the first value.
        db.put(&key, b"not a ChunkMeta", false).unwrap();
        expected.insert(hex::encode(&key), hex::encode(id));
    }
    for suffix in 0..15u8 {
        let id = [0x80, 0xff, 0xff, suffix];
        let key = legacy_access_key(&id);
        db.put(&key, [0u8; 12], false).unwrap();
        expected.insert(hex::encode(&key), hex::encode(id));
    }
    let before = records(&db);
    drop(db);

    let output = Command::new(std::env::current_exe().unwrap())
        .args([
            "--exact",
            "legacy_upgrade_rejection_subprocess",
            "--nocapture",
        ])
        .env(CHILD_DB_PATH, dir.path())
        .env(CHILD_PREFIX_LEN, "2")
        .output()
        .unwrap();
    assert!(
        output.status.success(),
        "child failed: {}",
        String::from_utf8_lossy(&output.stderr)
    );
    let stderr = String::from_utf8(output.stderr).unwrap();
    let lines: Vec<_> = stderr
        .lines()
        .filter(|line| line.starts_with(DIAGNOSTIC_PREFIX))
        .collect();
    assert_eq!(lines.len(), 10, "{stderr}");
    // Keep tracing on stdout so its ERROR events can be checked independently
    // of the unconditional stderr output, without process-global redirection.
    let stdout = String::from_utf8(output.stdout).unwrap();
    let logged: Vec<_> = stdout
        .lines()
        .filter_map(|line| {
            let index = line.find(DIAGNOSTIC_PREFIX)?;
            assert_eq!(line[..index].trim(), "ERROR", "{line}");
            Some(&line[index..])
        })
        .collect();
    assert_eq!(logged.len(), 10, "{stdout}");
    assert_eq!(logged, lines, "stderr and tracing diagnostics differ");
    let mut families = BTreeMap::<u8, usize>::new();
    for line in lines {
        let line = line.to_ascii_lowercase();
        let field = |name: &str| {
            line.split_whitespace()
                .find_map(|value| value.strip_prefix(name))
                .unwrap()
                .to_owned()
        };
        let family: u8 = field("family=").parse().unwrap();
        let key = field("db_key=");
        assert_eq!(field("prefix_len="), "2");
        assert_eq!(
            field("chunk_id="),
            *expected.get(&key).expect("diagnosed an unstored key")
        );
        assert_eq!(hex::decode(&key).unwrap()[0], family);
        *families.entry(family).or_default() += 1;
    }
    assert_eq!(families.get(&MetaKey::CHUNK_META_KEY_PREFIX), Some(&3));
    assert_eq!(
        families.get(&MetaKey::ACCESS_TIMESTAMP_KEY_PREFIX),
        Some(&7)
    );
    let db = RocksDB::open::<MetaMergeOp>(&config(dir.path(), 2).rocksdb).unwrap();
    assert_eq!(records(&db), before);
}

#[test]
fn existing_v6_ordered_ids_are_not_treated_as_unsafe_legacy_ids() {
    let dir = tempfile::tempdir().unwrap();
    let mut cfg = config(dir.path(), 0);
    cfg.rocksdb.create = true;
    let store = MetaStore::open(&cfg).unwrap();
    for id in [b"\x80\0".as_slice(), b"\xff\xff"] {
        store.add_chunk(id, &ChunkMeta::default(), true).unwrap();
    }
    drop(store);
    cfg.rocksdb.create = false;
    let store = MetaStore::open(&cfg).unwrap();
    for id in [b"\x80\0".as_slice(), b"\xff\xff"] {
        assert!(store.get_chunk_meta(id).unwrap().is_some());
    }
}
