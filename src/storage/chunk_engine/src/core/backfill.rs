use std::sync::{
    atomic::{AtomicBool, AtomicU64, Ordering},
    Arc, RwLock,
};

use lockmap::LruLockMap;

use crate::{
    Allocators, Bytes, ChunkArc, Engine, Error, MetaKey, MetaStore, Result, RocksDB, WorkerState,
};

/// Status of the fragment checksums backfill operation.
/// This is used to report progress to external monitoring or management tools.
#[derive(Clone, Debug, Default)]
pub struct BackfillStatus {
    /// Whether the backfill worker is currently running.
    pub is_running: bool,
    /// Total number of chunks detected in the system at the start of the operation.
    pub total: u64,
    /// Number of chunks still waiting to be processed.
    pub remaining: u64,
    /// Number of chunks successfully upgraded with fragment checksums.
    pub processed: u64,
    /// Number of chunks skipped (already upgraded, deleted, or in-flight).
    pub skipped: u64,
    /// Fatal error message if the worker crashed.
    pub error: Option<String>,
}

/// A background worker responsible for migrating existing chunks to the new
/// fine-grained checksum format.
pub struct BackfillWorker {
    pub meta_store: Arc<MetaStore>,
    pub meta_cache: Arc<LruLockMap<Bytes, ChunkArc>>,
    pub allocators: Allocators,
    pub backfill_state: Arc<BackfillState>,
}

/// Thread-safe state for the backfill worker, allowing status queries
/// while the worker is running in the background.
#[derive(Default)]
pub struct BackfillState {
    pub total: AtomicU64,
    pub processed: AtomicU64,
    pub skipped: AtomicU64,
    pub error: RwLock<Option<String>>,
}

impl BackfillState {
    /// Captures a snapshot of the current backfill progress.
    pub fn status(&self, is_running: bool) -> BackfillStatus {
        let total = self.total.load(Ordering::Relaxed);
        let processed = self.processed.load(Ordering::Relaxed);
        let skipped = self.skipped.load(Ordering::Relaxed);
        let remaining = total.saturating_sub(processed).saturating_sub(skipped);
        let error = self.error.read().unwrap().clone();

        BackfillStatus {
            is_running,
            total,
            remaining,
            processed,
            skipped,
            error,
        }
    }
}

impl BackfillWorker {
    /// The entry point for the background backfill thread.
    ///
    /// Manages worker lifecycle, state cleanup, and error reporting.
    pub fn backfill_worker_task(&self, stopping: &AtomicBool) -> WorkerState {
        // Reset state and get total count.
        self.backfill_state.processed.store(0, Ordering::Relaxed);
        self.backfill_state.skipped.store(0, Ordering::Relaxed);
        self.backfill_state.error.write().unwrap().take();

        let result = self.backfill_worker_task_inner(stopping);
        if let Err(e) = &result {
            let mut error_guard = self.backfill_state.error.write().unwrap();
            *error_guard = Some(e.to_string());
        }
        WorkerState::Stop
    }

    /// Inner implementation of the backfill worker task.
    ///
    /// It processes chunks in batches, reading their data, regenerating checksums,
    /// and updating the metadata store.
    fn backfill_worker_task_inner(&self, stopping: &AtomicBool) -> Result<()> {
        let total = self.meta_store.count_backfill()?;
        self.backfill_state.total.store(total, Ordering::Relaxed);

        if total == 0 {
            tracing::info!("backfill worker completed: no chunks to process");
            return Ok(());
        }

        let mut it = self.meta_store.iterator();
        let result = it.iterate(MetaKey::backfill_key_prefix(), |key, _| {
            let need_stop = stopping.load(Ordering::Relaxed);
            if need_stop {
                tracing::info!("backfill worker stopping as requested");
                return Err(Error::Interrupted(
                    "backfill worker stopping as requested".into(),
                ));
            }

            // 1. Get the next chunk ID from the backfill queue.
            let chunk_id = &key[1..];

            // 2. Lock the chunk in the cache.
            let mut entry = self.meta_cache.entry_by_ref(chunk_id);
            Engine::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)?;

            let Some(old_chunk) = entry.get() else {
                // Chunk has been deleted, just remove from backfill queue.
                self.meta_store.remove_backfill(chunk_id, false)?;
                self.backfill_state.skipped.fetch_add(1, Ordering::Relaxed);
                return Ok(());
            };
            let old_chunk = old_chunk.clone();
            drop(entry);

            // 3. Check if fragment checksums already exist or if it's an inline chunk.
            let meta = old_chunk.meta();
            if !meta.fragment_checksums.is_empty() || meta.is_inline() {
                self.meta_store.remove_backfill(chunk_id, false)?;
                self.backfill_state.skipped.fetch_add(1, Ordering::Relaxed);
                return Ok(());
            }

            // 4. Read the full chunk data.
            let mut new_chunk = old_chunk.as_ref().clone();
            new_chunk.regenerate_fragment_checksums(chunk_id)?;

            // 5. lock chunk and write the updated meta and remove from backfill queue.
            let mut entry = self.meta_cache.entry_by_ref(chunk_id);
            match entry.get() {
                Some(chunk) if Arc::ptr_eq(chunk, &old_chunk) => {
                    let mut write_batch = RocksDB::new_write_batch();
                    self.meta_store
                        .remove_backfill_mut(chunk_id, &mut write_batch);
                    self.meta_store.update_fragment_checksums_mut(
                        chunk_id,
                        new_chunk.meta(),
                        &mut write_batch,
                    )?;
                    self.meta_store.write(write_batch, false)?;

                    entry.insert(Arc::new(new_chunk));
                    self.backfill_state
                        .processed
                        .fetch_add(1, Ordering::Relaxed);
                }
                _ => {
                    // chunk is updated or deleted by other thread. the fragment checksums must have been handled already.
                    self.meta_store.remove_backfill(chunk_id, false)?;
                    self.backfill_state.skipped.fetch_add(1, Ordering::Relaxed);
                }
            }

            Ok(())
        });

        match result {
            Err(Error::Interrupted(_)) => {
                tracing::info!("backfill worker interrupted and stopping");
                Ok(())
            }
            Err(e) => {
                tracing::error!("backfill worker failed: {e:?}");
                Err(e)
            }
            Ok(n) => {
                tracing::info!("backfill worker completed: processed {n} chunks");
                Ok(())
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use crate::meta::MetaBatch;
    use crate::*;

    #[test]
    fn test_backfill_fragment_checksums() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 1. First create engine and write chunks with fragment checksums (current version).
        let engine = Engine::open(&config).unwrap();

        for i in 0..10u32 {
            let chunk_id = i.to_le_bytes();
            let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            engine.write(&chunk_id, &data, 0, checksum).unwrap();
        }

        // 2. Simulate old data by clearing fragment checksums and adding to backfill queue.
        // Note: We DON'T clear the cache here because that causes allocator state issues.
        // In reality, backfill is populated during version upgrade before any get() calls.
        {
            let mut write_batch = RocksDB::new_write_batch();
            for i in 0..10u32 {
                let chunk_id = i.to_le_bytes();
                let mut meta = engine
                    .meta_store
                    .get_chunk_meta(&chunk_id)
                    .unwrap()
                    .unwrap();
                meta.fragment_checksums.clear();
                engine
                    .meta_store
                    .update_fragment_checksums_mut(&chunk_id, &meta, &mut write_batch)
                    .unwrap();
                engine
                    .meta_store
                    .add_backfill_mut(&chunk_id, &mut write_batch);
            }
            engine.meta_store.write(write_batch, true).unwrap();
        }
        drop(engine);
        let engine = Engine::open(&config).unwrap();

        // 3. Verify chunks are in the backfill queue.
        let status = engine.query_backfill_status();
        assert!(!status.is_running);
        assert_eq!(status.processed, 0);
        assert_eq!(status.skipped, 0);
        assert!(status.error.is_none());

        // 4. Start the backfill worker.
        engine.start_backfill_worker();

        // Wait for backfill to complete.
        let start = std::time::Instant::now();
        loop {
            let status = engine.query_backfill_status();
            if status.remaining == 0 && !status.is_running {
                break;
            }
            assert!(start.elapsed() <= std::time::Duration::from_secs(10));
            std::thread::sleep(std::time::Duration::from_millis(100));
        }

        // 5. Verify the backfill completed successfully.
        let status = engine.query_backfill_status();
        assert!(!status.is_running);
        assert_eq!(status.total, 10);
        assert_eq!(status.remaining, 0);
        assert_eq!(status.processed, 10);
        assert_eq!(status.skipped, 0);
        assert!(status.error.is_none());

        // 6. Verify chunks now have fragment checksums by checking the meta_store directly.
        for i in 0..10u32 {
            let chunk_id = i.to_le_bytes();
            let meta = engine
                .meta_store
                .get_chunk_meta(&chunk_id)
                .unwrap()
                .unwrap();

            assert!(!meta.fragment_checksums.is_empty());
            assert_eq!(meta.fragment_checksums.len(), 1); // CHUNK_SIZE_SMALL is 64KiB = 1 fragment.

            // Verify the fragment checksum is correct.
            let expected_checksum = crc32c::crc32c(&vec![i as u8; CHUNK_SIZE_SMALL.into()]);
            assert_eq!(meta.fragment_checksums[0], expected_checksum);
            assert_eq!(meta.checksum, expected_checksum);
        }
    }

    #[test]
    fn test_backfill_worker_reentrant() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        let engine = Engine::open(&config).unwrap();

        // Start should be reentrant - calling multiple times is safe.
        engine.start_backfill_worker();
        engine.start_backfill_worker();
        engine.start_backfill_worker();
        std::thread::sleep(std::time::Duration::from_millis(10));

        // Stop should be reentrant - calling multiple times is safe.
        engine.stop_backfill_worker();
        engine.stop_backfill_worker();
        engine.stop_backfill_worker();

        // Start/stop should work after stopping.
        engine.start_backfill_worker();
        engine.stop_backfill_worker();
    }

    #[test]
    fn test_backfill_skips_chunks_with_existing_checksums() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 1. Create engine and write chunks.
        let engine = Engine::open(&config).unwrap();
        const N: u64 = 30;

        for i in 0..N {
            let chunk_id = i.to_le_bytes();
            let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            engine.write(&chunk_id, &data, 0, checksum).unwrap();
        }

        // 2. Simulate mixed old/new data - some with checksums, some without.
        {
            let mut write_batch = RocksDB::new_write_batch();
            for i in 0..N {
                let chunk_id = i.to_le_bytes();

                let mut meta = engine
                    .meta_store
                    .get_chunk_meta(&chunk_id)
                    .unwrap()
                    .unwrap();

                if i % 3 == 1 {
                    meta.fragment_checksums.clear();
                    engine
                        .meta_store
                        .update_fragment_checksums_mut(&chunk_id, &meta, &mut write_batch)
                        .unwrap();
                } else if i % 3 == 2 {
                    engine.remove(&chunk_id).unwrap();
                }

                // Add all to backfill queue.
                engine
                    .meta_store
                    .add_backfill_mut(&chunk_id, &mut write_batch);
            }
            engine.meta_store.write(write_batch, true).unwrap();
        }
        drop(engine);

        let engine = Engine::open(&config).unwrap();
        engine.start_backfill_worker();

        // Wait for completion.
        let start = std::time::Instant::now();
        loop {
            let status = engine.query_backfill_status();
            if !status.is_running {
                break;
            }
            assert!(start.elapsed() <= std::time::Duration::from_secs(10));
            std::thread::sleep(std::time::Duration::from_millis(100));
        }

        let status = engine.query_backfill_status();
        assert_eq!(status.total, N);
        assert_eq!(status.processed, N / 3);
        assert_eq!(status.skipped, N / 3 * 2);
        assert!(status.error.is_none());
    }

    #[test]
    fn test_backfill_stops_on_drop() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        {
            let engine = Engine::open(&config).unwrap();
            engine.start_backfill_worker();
            // Engine drops here, should stop the worker.
        }

        // Reopen to ensure no issues.
        let engine = Engine::open(&config).unwrap();
        let status = engine.query_backfill_status();
        assert!(!status.is_running);
    }

    #[test]
    fn test_backfill_version_upgrade() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 1. Create engine with V2 version.
        {
            let meta_config = MetaStoreConfig {
                rocksdb: RocksDBConfig {
                    path: dir.path().join("meta"),
                    create: true,
                    ..Default::default()
                },
                ..Default::default()
            };
            let meta_store = MetaStore::open(&meta_config).unwrap();
            meta_store
                .set_version(MetaStore::V2_TIMESTAMP_WITH_META)
                .unwrap();
        }

        // 2. Open engine - this should trigger version upgrade.
        let engine = Engine::open(&config).unwrap();

        // Verify all migrations completed.
        let version = engine.meta_store.get_version().unwrap();
        assert_eq!(version, MetaStore::LATEST_VERSION);
    }

    #[test]
    fn test_backfill_with_checksum_mismatched() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        const N: u64 = 20000;

        // 1. Create engine and write chunks.
        let engine = Engine::open(&config).unwrap();
        let chunk_id = &N.to_be_bytes();
        let data = b"world";
        let checksum = crc32c::crc32c(data);
        let chunk = engine.write(chunk_id, data, 0, checksum).unwrap();

        // 2. Corrupt the chunk data on disk to simulate checksum mismatch.
        chunk.pwrite(b"corrupted", 0, false).unwrap();

        // 3. Simulate old data by clearing fragment checksums and adding to backfill queue.
        let mut write_batch = RocksDB::new_write_batch();
        let mut meta = chunk.meta().clone();
        meta.fragment_checksums.clear();
        engine
            .meta_store
            .update_fragment_checksums_mut(chunk_id, &meta, &mut write_batch)
            .unwrap();
        engine.meta_store.write(write_batch, true).unwrap();

        // 4. Add lots of inline chunks. This is to ensure that backfill processes multiple chunks
        //    and reports progress before hitting the corrupted chunk.
        let chunk_id = 0u64.to_be_bytes();
        let bytes = "hello world!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            ..Default::default()
        };
        let chunk = engine.update(&chunk_id, &mut req).unwrap();
        let meta = chunk.meta().clone();
        assert!(chunk.meta().is_inline());

        let mut batch = MetaBatch::new();
        for i in 0..N {
            engine
                .meta_store
                .add_chunk_mut(&i.to_be_bytes(), &meta, &mut batch)
                .unwrap();
        }
        engine.meta_store.write(batch.finish(), true).unwrap();

        engine
            .meta_store
            .set_version(MetaStore::V2_TIMESTAMP_WITH_META)
            .unwrap();

        drop(engine);

        // 5. Reopen engine - this should trigger backfill.
        let engine = Engine::open(&config).unwrap();
        engine.start_backfill_worker();
        std::thread::sleep(std::time::Duration::from_millis(100));
        engine.stop_backfill_worker();
        engine.start_backfill_worker();

        // Wait for backfill to complete.
        let start = std::time::Instant::now();
        loop {
            let status = engine.query_backfill_status();
            if !status.is_running {
                break;
            }
            assert!(start.elapsed() <= std::time::Duration::from_secs(10));
            std::thread::sleep(std::time::Duration::from_millis(100));
        }

        // 6. Verify that backfill reported an error due to checksum mismatch.
        let status = engine.query_backfill_status();
        println!("error: {}", status.error.unwrap());

        // 7. Restarting the backfill worker.
        engine.start_backfill_worker();
        loop {
            let status = engine.query_backfill_status();
            if !status.is_running {
                break;
            }
            assert!(start.elapsed() <= std::time::Duration::from_secs(10));
            std::thread::sleep(std::time::Duration::from_millis(100));
        }

        // 8. Re-verify that backfill reported an error due to checksum mismatch.
        let status = engine.query_backfill_status();
        println!("error: {}", status.error.unwrap());
    }
}
