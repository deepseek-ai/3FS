use super::super::*;
use crate::meta::MetaBatch;
use lockmap::{LruEntry, LruLockMap};
use serde::Deserialize;
use std::collections::{BTreeMap, BTreeSet};
use std::ops::Deref;
use std::path::PathBuf;

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};

#[derive(Debug, Default, Deserialize)]
pub struct EngineConfig {
    pub path: PathBuf,
    pub create: bool,
    pub prefix_len: usize,
    pub use_direct_io_for_wal: bool,
    pub use_direct_reads: bool,
    pub max_background_jobs: u32,
    /// Size of the RocksDB block cache in bytes. 0 means no custom block cache.
    pub block_cache_size: u64,
    /// Maximum number of entries in the metadata cache (LRU). 0 means use the default (1 << 30).
    #[serde(default)]
    pub meta_cache_max_size: usize,
    /// Optional standalone path for the chunk meta RocksDB.
    /// `None` (default) keeps the legacy layout: `{path}/meta`.
    #[serde(default)]
    pub meta_rocksdb_path: Option<PathBuf>,
    /// RocksDB statistics level, numbered as in the C++ `StatsLevel`.
    #[serde(default)]
    pub stats_level: StatsLevel,
}

/// Per-chunk options for [`Engine::batch_get`].
#[derive(Clone, Copy, Debug, Default)]
pub struct GetOption {
    /// If true, update `access_timestamp.primary_ts` and increment `access_count`.
    pub update_primary_ts: bool,
    /// If true, update `access_timestamp.secondary_ts` (does **not** increment `access_count`).
    pub update_secondary_ts: bool,
}

#[derive(Clone)]
pub struct Engine {
    pub meta_store: Arc<MetaStore>,
    pub allocators: Allocators,
    pub meta_cache: Arc<LruLockMap<Bytes, ChunkArc>>,
    pub workers: Arc<Mutex<Vec<Worker>>>,
    pub allow_to_allocate: Arc<AtomicBool>,
    pub prefix_len: usize,
    pub use_direct_io_for_wal: bool,
    pub writing_list: Arc<WritingList>,
    backfill_worker: Arc<Mutex<Worker>>,
    backfill_state: Arc<BackfillState>,
    background_writer: Arc<BackgroundWriter>,
}

const MAX_CHUNK_METADATA_RESULTS: u32 = 1 << 22;

type CacheEntry<'a> = LruEntry<'a, Bytes, ChunkArc>;

impl Engine {
    pub fn open(config: &EngineConfig) -> Result<Self> {
        let meta_rocksdb_path = if let Some(path) = &config.meta_rocksdb_path {
            let exists = path.try_exists().map_err(|e| {
                Error::IoError(format!("check meta rocksdb path {path:?} fail: {e:?}"))
            })?;
            if config.create && exists {
                return Err(Error::InvalidArg(format!(
                    "meta rocksdb path {path:?} already exists in create mode"
                )));
            }
            if !config.create && !exists {
                return Err(Error::InvalidArg(format!(
                    "meta rocksdb path {path:?} does not exist in non-create mode"
                )));
            }
            path.clone()
        } else {
            config.path.join("meta")
        };
        if config.create {
            // RocksDB only creates the final DB directory itself; make sure the
            // whole path exists when a standalone meta path is configured.
            std::fs::create_dir_all(&meta_rocksdb_path).map_err(|e| {
                Error::IoError(format!(
                    "create meta rocksdb dir {meta_rocksdb_path:?} fail: {e:?}"
                ))
            })?;
        }
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: meta_rocksdb_path,
                create: config.create,
                read_only: false,
                use_direct_io_for_wal: config.use_direct_io_for_wal,
                use_direct_reads: config.use_direct_reads,
                max_background_jobs: config.max_background_jobs,
                block_cache_size: config.block_cache_size,
                stats_level: config.stats_level,
            },
            prefix_len: config.prefix_len,
        };

        let mut meta_store = MetaStore::open(&meta_config)?;
        let uncommitted_chunks = meta_store.occupy_uncommitted_positions()?;
        let meta_store = Arc::new(meta_store);
        let allocators = Allocators::new(&config.path, config.create, meta_store.clone())?;
        let meta_cache_max_size = if config.meta_cache_max_size > 0 {
            config.meta_cache_max_size
        } else {
            1 << 30
        };
        let meta_cache = Arc::new(LruLockMap::with_options(meta_cache_max_size, 1 << 20, 256));
        meta_cache.set_max_evict(4);

        let background_writer = BackgroundWriter::new(meta_store.clone(), 4096);

        let engine = Self {
            meta_store: meta_store.clone(),
            allocators,
            meta_cache,
            workers: Default::default(),
            allow_to_allocate: Arc::new(AtomicBool::new(true)),
            prefix_len: config.prefix_len,
            use_direct_io_for_wal: config.use_direct_io_for_wal,
            writing_list: Default::default(),
            backfill_worker: Default::default(),
            backfill_state: Default::default(),
            background_writer: Arc::new(background_writer),
        };

        if !uncommitted_chunks.is_empty() {
            // resume writing chunks in memory.
            for (chunk_id, meta, occupied, is_remove) in &uncommitted_chunks {
                engine.get(chunk_id)?;

                let prefix: Bytes = chunk_id[..engine.prefix_len].into();
                let mut writing_list = engine.writing_list.entry(prefix).or_default();
                let chunk = engine.allocators.reference_with_kinds(
                    ChunkOwner::from_chunk_id(chunk_id),
                    meta.clone(),
                    occupied,
                )?;
                writing_list.insert(
                    chunk_id.clone(),
                    WritingHolder {
                        chunk,
                        abort: true,
                        is_remove: *is_remove,
                    },
                );
            }
            meta_store.vacate_uncommitted_positions(uncommitted_chunks)?;
        }

        // MetaStore::open already completed the migrations. This idempotent call
        // uses the public entry point retained for API compatibility; it is not
        // a separate migration path.
        engine.upgrade_version()?;

        Ok(engine)
    }

    pub fn used_size(&self) -> UsedSize {
        self.allocators.used_size()
    }

    pub fn count_chunk_sizes(&self) -> Vec<(Size, UsedSize)> {
        self.allocators.count_chunk_sizes()
    }

    /// Return the current number of entries in the metadata LRU cache.
    pub fn meta_cache_len(&self) -> usize {
        self.meta_cache.len()
    }

    /// Number of point lookups and their total microseconds since the previous call to this
    /// method.
    pub fn take_rocksdb_db_get_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.meta_store.take_rocksdb_db_get_count_micros()
    }

    /// Number of iterator seeks and their total microseconds since the previous call to this
    /// method.
    pub fn take_rocksdb_db_seek_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.meta_store.take_rocksdb_db_seek_count_micros()
    }

    /// Block cache hit count since the previous call to this method.
    pub fn take_rocksdb_block_cache_hit_count(&self) -> u64 {
        self.meta_store.take_rocksdb_block_cache_hit_count()
    }

    /// Block cache miss count since the previous call to this method.
    pub fn take_rocksdb_block_cache_miss_count(&self) -> u64 {
        self.meta_store.take_rocksdb_block_cache_miss_count()
    }

    /// Write bytes since the previous call to this method.
    pub fn take_rocksdb_db_write_bytes(&self) -> u64 {
        self.meta_store.take_rocksdb_db_write_bytes()
    }

    /// `DB::Write` count and microseconds since the previous call to this method.
    pub fn take_rocksdb_db_write_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.meta_store.take_rocksdb_db_write_count_micros()
    }

    /// WAL fdatasync count and microseconds since the previous call to this method.
    pub fn take_rocksdb_wal_sync_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.meta_store.take_rocksdb_wal_sync_count_micros()
    }

    /// Immutable memtables waiting to be flushed, current value.
    pub fn rocksdb_immutable_memtable_count(&self) -> u64 {
        self.meta_store.rocksdb_immutable_memtable_count()
    }

    /// Metadata RocksDB flush write bytes since the previous call to this method.
    /// The first call returns writes since open; discard it to establish a baseline.
    /// All clones and callers share this counter's baseline. Compaction sampling is independent.
    /// Excludes compaction, WAL and chunk-file writes. Progress is published near
    /// flush completion, so short-interval rates can be uneven.
    pub fn take_rocksdb_flush_write_bytes(&self) -> u64 {
        self.meta_store.take_rocksdb_flush_write_bytes()
    }

    /// Files in level 0, current value.
    pub fn rocksdb_level0_file_count(&self) -> u64 {
        self.meta_store.rocksdb_level0_file_count()
    }

    /// Metadata RocksDB compaction write bytes since the previous call to this method.
    /// The first call returns writes since open; discard it to establish a baseline.
    /// All clones and callers share this counter's baseline. Flush sampling is independent.
    /// Includes manual compactions; excludes WAL, flush and chunk-file writes.
    /// RocksDB publishes progress in batches, so short-interval rates can be uneven.
    pub fn take_rocksdb_compaction_write_bytes(&self) -> u64 {
        self.meta_store.take_rocksdb_compaction_write_bytes()
    }

    /// Write stall microseconds since the previous call to this method.
    /// The first call returns stalls since open; discard it to establish a baseline.
    /// All clones and callers share this counter's baseline.
    pub fn take_rocksdb_stall_micros(&self) -> u64 {
        self.meta_store.take_rocksdb_stall_micros()
    }

    /// Hot-update the maximum number of entries in the metadata LRU cache.
    pub fn set_meta_cache_max_size(&self, max_size: u64) {
        self.meta_cache.set_max_size(max_size as usize)
    }

    pub fn set_rocksdb_stats_level(&self, rocksdb_stats_level: StatsLevel) {
        self.meta_store.set_rocksdb_stats_level(rocksdb_stats_level)
    }

    pub fn allocate_groups(
        &self,
        min_remain: usize,
        max_remain: usize,
        batch_size: usize,
    ) -> usize {
        self.allocators.allocate_groups(
            if self.allow_to_allocate.load(Ordering::Acquire) {
                min_remain
            } else {
                0
            },
            max_remain,
            batch_size,
            false,
        )
    }

    pub fn allocate_ultra_groups(
        &self,
        min_remain: usize,
        max_remain: usize,
        batch_size: usize,
    ) -> usize {
        self.allocators.allocate_groups(
            if self.allow_to_allocate.load(Ordering::Acquire) {
                min_remain
            } else {
                0
            },
            max_remain,
            batch_size,
            true,
        )
    }

    /// Select up to one group per eligible size class whose [`UsedSize::reserved_size`]
    /// exceeds `max_reserved_bytes`. Return the group count and bytes passed to
    /// chunk-file writes during this call.
    pub fn compact_groups(
        &self,
        max_reserved_bytes: u64,
        ultra_group: bool,
    ) -> CompactGroupsResult {
        let group_ids = self
            .allocators
            .get_compact_tasks(max_reserved_bytes, ultra_group);

        let mut metrics = CompactGroupsResult::default();
        for group_id in group_ids {
            let mut moved = false;
            let mut it = self.meta_store.iterator();
            let result = it.iterate(
                MetaKey::group_to_chunks_key_prefix(group_id),
                |key, chunk_id| {
                    let pos = MetaKey::parse_pos_to_chunk_key(key)?;
                    moved |= self
                        .move_chunk_with_write_bytes(chunk_id, Some(pos), &mut metrics.write_bytes)?
                        .is_some();
                    Ok(())
                },
            );
            match result {
                Ok(_) if moved => metrics.compacted_groups += 1,
                Ok(_) => {}
                Err(e) => tracing::error!("compact group {:?} failed: {:?}", group_id, e),
            }
            self.allocators.finish_compact_task(group_id);
        }

        metrics
    }

    pub fn start_allocate_workers(&self, num: usize) {
        let workers = (0..num)
            .map(|i| {
                let allocators = self.allocators.clone();
                WorkerBuilder::default()
                    .name(format!("Allocate{i}"))
                    .spawn(move |_| {
                        let finish = allocators.allocate_groups(1, 2, 2, false);
                        if finish != 0 {
                            WorkerState::Continue
                        } else {
                            WorkerState::Wait(std::time::Duration::from_millis(100))
                        }
                    })
            })
            .collect::<Vec<_>>();

        self.workers.lock().unwrap().extend(workers);
    }

    pub fn stop_and_join(&self) {
        self.stop_backfill_worker();

        let mut workers = self.workers.lock().unwrap();
        for mut worker in workers.drain(..) {
            worker.stop_and_join();
        }

        self.background_writer.stop_and_join();
    }

    pub fn set_allow_to_allocate(&self, val: bool) {
        self.allow_to_allocate.store(val, Ordering::Release)
    }

    pub fn speed_up_quit(&self) {
        // There is a memory leak and should only be called when the process exits.
        let _ = Arc::into_raw(self.meta_cache.clone());
        let _ = Arc::into_raw(self.writing_list.clone());
    }

    pub fn get(&self, chunk_id: &[u8]) -> Result<Option<ChunkArc>> {
        let mut entry = self.meta_cache.entry_by_ref(chunk_id);
        Self::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)
    }

    /// Fetch a chunk by ID, using the provided cache entry to avoid redundant lookups.
    ///
    /// If the chunk is not in the cache, it is loaded from the metadata store.
    pub(crate) fn get_with_entry(
        chunk_id: &[u8],
        entry: &mut CacheEntry,
        meta_store: &MetaStore,
        allocators: &Allocators,
    ) -> Result<Option<ChunkArc>> {
        let owner = ChunkOwner::from_chunk_id(chunk_id);
        match entry.get() {
            Some(chunk) if chunk.owner() != owner => Err(Error::MetaError(format!(
                "cached chunk owner mismatch: key {}, position {:?}, owner {:?}",
                hex::encode_upper(chunk_id),
                chunk.meta().pos,
                chunk.owner(),
            ))),
            Some(chunk) => Ok(Some(chunk.clone())),
            None => {
                let meta = meta_store.get_chunk_meta(chunk_id)?;
                if let Some(mut meta) = meta {
                    meta.set_default_etag_if_need();
                    let chunk =
                        Arc::new(allocators.reference(owner, meta, ReferenceKind::Persisted)?);
                    entry.insert(chunk.clone());
                    Ok(Some(chunk))
                } else {
                    Ok(None)
                }
            }
        }
    }

    /// Fetch chunks by IDs in batch.
    ///
    /// Each entry in `chunk_map` maps a chunk ID to a `(GetOption, Option<ChunkArc>)` pair.
    /// The `GetOption` controls per-chunk behaviour:
    /// - `update_primary_ts`: update the chunk's `access_timestamp.primary_ts` to the current
    ///   second-level timestamp (monotonically) and increment `access_count`.
    /// - `update_secondary_ts`: same for `secondary_ts` (does **not** increment `access_count`).
    ///
    /// If `allow_uncommitted` is true, after fetching committed data the function overlays
    /// any in-progress (uncommitted) writes from the writing list for all chunks in the batch.
    ///
    /// A single second-level timestamp is obtained per call and shared across all chunks
    /// that request a timestamp update. Changes are submitted to the background writer
    /// for asynchronous persistence to RocksDB and the in-memory cache is updated
    /// immediately so subsequent reads see the new values.
    /// Returns `Ok(true)` if the submit to the background writer had to wait
    /// (channel was full), `Ok(false)` otherwise.
    pub fn batch_get(
        &self,
        chunk_map: &mut BTreeMap<&[u8], (GetOption, Option<ChunkArc>)>,
        allow_uncommitted: bool,
    ) -> Result<bool> {
        if chunk_map.is_empty() {
            return Ok(false);
        }

        let now_secs = AccessTimestamp::now_secs();
        let mut write_batch = RocksDB::new_write_batch();

        let mut entries = Vec::with_capacity(chunk_map.len());
        for (chunk_id, (opt, value)) in chunk_map.iter_mut() {
            let mut entry = self.meta_cache.entry_by_ref(chunk_id);
            let mut old_chunk =
                Self::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)?;

            let update_primary_ts = opt.update_primary_ts;
            let update_secondary_ts = opt.update_secondary_ts;
            if update_primary_ts || update_secondary_ts {
                if let Some(chunk) = &old_chunk {
                    let old_ts = chunk.meta().access_timestamp;
                    let old_access_count = chunk.meta().access_count;
                    let mut new_ts = old_ts;
                    if update_primary_ts {
                        new_ts = new_ts.with_primary_ts(now_secs);
                    }
                    if update_secondary_ts {
                        new_ts = new_ts.with_secondary_ts(now_secs);
                    }
                    // Increment access_count only when update_primary_ts is requested.
                    let new_access_count = if update_primary_ts {
                        old_access_count.saturating_add(1)
                    } else {
                        old_access_count
                    };
                    // Write if timestamp changed OR access_count changed.
                    if new_ts != old_ts || new_access_count != old_access_count {
                        self.meta_store.update_access_timestamp_mut(
                            chunk_id,
                            old_ts,
                            new_ts,
                            new_access_count,
                            &mut write_batch,
                        );

                        let mut new_chunk = chunk.as_ref().clone();
                        new_chunk.update_access_timestamp(new_ts, new_access_count);
                        old_chunk = Some(Arc::new(new_chunk));
                    }
                }
            }

            *value = old_chunk;
            entries.push(entry);
        }

        let mut waited = false;
        if !write_batch.is_empty() {
            waited = !self.background_writer.submit(write_batch);
            for (entry, (_, value)) in entries.iter_mut().zip(chunk_map.values()) {
                if let Some(chunk) = value {
                    entry.insert(chunk.clone());
                }
            }
        }

        if allow_uncommitted {
            let prefix: Bytes = chunk_map.first_key_value().unwrap().0[..self.prefix_len].into();
            let writing_list = self.writing_list.entry(prefix).or_default();
            for (&chunk_id, (_, value)) in chunk_map.iter_mut() {
                if let Some(holder) = writing_list.get(chunk_id) {
                    *value = Some(Arc::new(holder.chunk.clone()));
                }
            }
        }

        Ok(waited)
    }

    /// Relocate a disk chunk, skipping missing or inline chunks and versions
    /// that change before the relocation can be committed.
    /// When `expected_pos` is provided, skip chunks without it and relocate
    /// chunks with a 64 KiB tail only from its group.
    pub fn move_chunk(
        &self,
        chunk_id: &[u8],
        expected_pos: Option<Position>,
    ) -> Result<Option<ChunkArc>> {
        self.move_chunk_with_write_bytes(chunk_id, expected_pos, &mut 0)
    }

    fn move_chunk_with_write_bytes(
        &self,
        chunk_id: &[u8],
        expected_pos: Option<Position>,
        write_bytes: &mut u64,
    ) -> Result<Option<ChunkArc>> {
        // 1. get chunk and keep reference.
        let old_chunk = match self.get(chunk_id)? {
            Some(chunk) => chunk,
            None => return Ok(None),
        };
        // A compaction snapshot can outlive a replacement or inline conversion.
        // Relocate the chunk only if it still contains the selected position.
        if old_chunk.is_inline()
            || expected_pos.is_some_and(|pos| !old_chunk.meta().contains_position(pos))
        {
            return Ok(None);
        }

        // 2. Preserve layouts with a 64 KiB tail by relocating extents from
        // the selected group. Other layouts consolidate when moved.
        let new_chunk = old_chunk.copy_chunk_with_write_bytes(
            &self.allocators,
            expected_pos.map(|pos| pos.group_id()),
            write_bytes,
        )?;

        // 3. replace chunk.
        let mut entry = self.meta_cache.entry_by_ref(chunk_id);
        match entry.get() {
            Some(chunk) if Arc::ptr_eq(chunk, &old_chunk) => {
                // Mark the new chunk as dirty if using Direct I/O for WAL.
                // This is required because copy_chunk() performs pwrite() directly,
                // which bypasses persist_chunks_prepare() logic that normally adds dirty chunk entries.
                let mut batch = MetaBatch::new();
                if self.use_direct_io_for_wal && !new_chunk.meta().is_inline() {
                    self.meta_store
                        .add_dirty_chunk_mut(chunk_id, batch.as_write_batch_mut());
                }

                self.meta_store.move_chunk_mut(
                    chunk_id,
                    old_chunk.meta(),
                    new_chunk.meta(),
                    false, // Physical relocation does not commit an in-flight write.
                    &mut batch,
                )?;

                self.meta_store.write(batch.finish(), true)?;

                self.publish_positions(
                    Some(old_chunk.meta()),
                    Some(new_chunk.meta()),
                    new_chunk.owner(),
                );

                let new_chunk = Arc::new(new_chunk);
                entry.insert(new_chunk.clone());
                Ok(Some(new_chunk))
            }
            _ => Ok(None), // chunk is updated or deleted by other thread.
        }
    }

    pub fn write(
        &self,
        chunk_id: &[u8],
        data: &[u8],
        offset: u32,
        checksum: u32,
    ) -> Result<ChunkArc> {
        self.update(
            chunk_id,
            &mut UpdateReq {
                checksum,
                length: data.len() as _,
                offset,
                data: data.as_ptr() as u64,
                ..Default::default()
            },
        )
    }

    pub fn remove(&self, chunk_id: &[u8]) -> Result<ChunkArc> {
        self.update(
            chunk_id,
            &mut UpdateReq {
                is_remove: true,
                ..Default::default()
            },
        )
    }

    pub fn truncate(&self, chunk_id: &[u8], length: u32) -> Result<ChunkArc> {
        self.update(
            chunk_id,
            &mut UpdateReq {
                is_truncate: true,
                offset: length,
                ..Default::default()
            },
        )
    }

    pub fn update(&self, chunk_id: &[u8], req: &mut UpdateReq) -> Result<ChunkArc> {
        let chunk = self.update_chunk(chunk_id, req)?;
        self.persist_chunks(&[&chunk], false, &mut Default::default())?;
        self.commit_chunk(chunk, false)
    }

    pub fn update_chunk(&self, chunk_id: &[u8], req: &mut UpdateReq) -> Result<WritingChunk> {
        req.out_checksum_mismatch_source = ChecksumMismatchSource::Unknown as u8;
        req.out_checksum_mismatch_expected = 0;
        req.out_checksum_mismatch_actual = 0;
        // Allocation and data mutation are writes. Individual pread failures
        // override this value at their source.
        req.out_io_error_source = UpdateIoErrorSource::Write as u8;

        if chunk_id.len() < self.prefix_len {
            return Err(Error::InvalidArg(format!(
                "chunk id {:?} is too short for prefix {}",
                chunk_id, self.prefix_len
            )));
        }
        if req.is_syncing && req.offset != 0 {
            // syncing chunk must start from offset 0.
            return Err(Error::InvalidArg(format!(
                "chunk id {:?} syncing chunk must start from offset 0",
                chunk_id
            )));
        }

        if !req.is_remove
            && req
                .offset
                .checked_add(req.length)
                .is_none_or(|len| len as u64 > CHUNK_SIZE_ULTRA.0)
        {
            return Err(Error::InvalidArg(
                "chunk length exceeds maximum capacity".into(),
            ));
        }

        // 1. prepare update info.
        let data = if req.length != 0 {
            let data =
                unsafe { std::slice::from_raw_parts(req.data as *const _, req.length as usize) };
            if req.without_checksum {
                req.checksum = crc_fast::crc32_iscsi(data);
            }
            data
        } else {
            &[]
        };

        // 2. get old chunk.
        let old_chunk = {
            let begin = std::time::Instant::now();
            let mut entry = self.meta_cache.entry_by_ref(chunk_id);
            req.meta_lock_times += 1;
            req.meta_lock_latency += begin.elapsed().as_micros() as u64;
            let begin = std::time::Instant::now();
            let chunk =
                Self::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)?;
            req.meta_lookup_times += 1;
            req.meta_lookup_latency += begin.elapsed().as_micros() as u64;
            chunk
        };
        let old_access_timestamp = match &old_chunk {
            Some(chunk) => {
                let meta = chunk.meta();
                req.out_commit_ver = meta.chunk_ver;
                req.out_chain_ver = meta.chain_ver;
                req.out_checksum = meta.checksum;
                req.out_etag = meta.etag.as_slice().into();
                meta.access_timestamp
            }
            None => {
                if req.is_remove && req.update_ver > 0 {
                    req.out_commit_ver = req.update_ver - 1;
                } else {
                    req.out_commit_ver = 0;
                }
                req.out_chain_ver = req.chain_ver;
                req.out_checksum = 0;
                req.out_non_existent = true;
                req.out_etag.clear();
                AccessTimestamp::default()
            }
        };

        // 3. check version.
        if req.chain_ver < req.out_chain_ver {
            return Err(Error::ChainVersionMismatch(format!(
                "req.chain_ver {} < meta.chain_ver {}",
                req.chain_ver, req.out_chain_ver
            )));
        }

        let new_chunk_ver = if req.is_syncing {
            req.update_ver
        } else if req.update_ver > 0 {
            if req.update_ver <= req.out_commit_ver {
                return Err(Error::ChunkCommittedUpdate(format!(
                    "committed update {} <= {}",
                    req.update_ver, req.out_commit_ver
                )));
            } else if req.update_ver > req.out_commit_ver + 1 {
                return Err(Error::ChunkMissingUpdate(format!(
                    "missing update {} > {} + 1",
                    req.update_ver, req.out_commit_ver
                )));
            }
            req.update_ver
        } else {
            req.out_commit_ver + 1
        };

        if req.fail_if_exists && !req.is_syncing && old_chunk.is_some() {
            return Err(Error::ChunkAlreadyExists);
        }

        if !req.is_syncing && !req.expected_tag.is_empty() && req.expected_tag != req.out_etag {
            // If the chunk does not exist and tag_match_or_create is set, bypass the ETag
            // check and proceed as a creation. If the chunk exists, the mismatch is still an error.
            let non_existent_tolerated = old_chunk.is_none() && req.tag_match_or_create;
            if !non_existent_tolerated {
                return Err(Error::ChunkETagMismatch(format!(
                    "expected {} != real {}",
                    hex::encode_upper(req.expected_tag),
                    hex::encode_upper(&req.out_etag)
                )));
            }
        }

        if !req.is_syncing && req.max_access_timestamp != 0 {
            let access_timestamp = match &old_chunk {
                Some(chunk) => chunk.meta().access_timestamp,
                None => AccessTimestamp::default(),
            };
            let max = AccessTimestamp::from_u64(req.max_access_timestamp);
            // Both components of the chunk's access_timestamp must be <= the bound.
            // This tolerates minor per-replica divergence: any replica whose
            // access_timestamp falls within [0, max] on both axes is allowed through.
            if access_timestamp.primary_ts() > max.primary_ts()
                || access_timestamp.secondary_ts() > max.secondary_ts()
            {
                return Err(Error::ChunkAccessTimestampMismatch(format!(
                    "access_timestamp {} exceeds max {}",
                    access_timestamp, max
                )));
            }
        }

        // 4. do update.
        let mut new_chunk = match old_chunk {
            Some(old_chunk) if req.is_remove => old_chunk.as_ref().clone(),
            // InlineChunk already specifies a whole-chunk replacement, including
            // when the previous version was stored on disk.
            _ if req.inline_chunk => self.update_inline_chunk(chunk_id, req, data)?,
            Some(old_chunk) if old_chunk.is_inline() => {
                if !req.is_syncing && (!req.is_put || req.is_truncate || req.is_extend) {
                    return Err(Error::InvalidArg(
                        "replacing an inline chunk with a non-inline chunk requires PutChunk"
                            .into(),
                    ));
                }
                // A PUT does not preserve old bytes. Allocate a new disk chunk
                // without reading the inline chunk through the file I/O path.
                self.write_new_chunk(chunk_id, req, data)?
            }
            None if req.is_remove => self
                .allocators
                .allocate_inline_chunk(ChunkOwner::from_chunk_id(chunk_id), Size::zero())?,
            Some(old_chunk) if req.uses_64kib_extents() => {
                if req.is_syncing || req.is_put {
                    if data.is_empty() && req.offset == 0 {
                        Chunk::verify_rewrite_checksum(
                            0,
                            req.checksum,
                            ChecksumMismatchSource::IncomingWrite,
                            req,
                        )?;
                    }
                    self.write_new_chunk(chunk_id, req, data)?
                } else {
                    let len = old_chunk.meta().len;
                    let end = req.offset + req.length;
                    let capacity = old_chunk.capacity();
                    let growth = end
                        .saturating_sub(capacity)
                        .next_multiple_of(FRAGMENT_SIZE as u32);
                    let allow = self.allow_to_allocate.load(Ordering::Acquire);
                    let pending_tail = self.pending_append_tail(chunk_id, &old_chunk, capacity);
                    if (req.offset < len && (req.is_truncate && !req.is_extend || !data.is_empty()))
                        || old_chunk.meta().fragment_checksums.len()
                            != (len as usize).div_ceil(FRAGMENT_SIZE)
                        || u64::from(capacity + growth) > CHUNK_SIZE_ULTRA.0
                        || pending_tail.is_some()
                    {
                        old_chunk.rewrite_64kib_extents(
                            data,
                            req,
                            &self.allocators,
                            allow,
                            pending_tail,
                        )?
                    } else {
                        let mut new_chunk = old_chunk.as_ref().clone();
                        new_chunk.append_growing(data, req, &self.allocators, allow)?;
                        new_chunk
                    }
                }
            }
            Some(old_chunk)
                if req.is_syncing
                    || req.is_put
                    // A shorter version must not share a position with an older
                    // reader: a later append could overwrite that reader's tail.
                    || (req.is_truncate && !req.is_extend && req.offset < old_chunk.meta().len)
                    || (req.length > 0 && req.offset < old_chunk.meta().len)
                    || (req.offset + req.length > old_chunk.capacity()
                        && (req.disable_append_optimization || req.exact_chunk_size
                            || !old_chunk.capacity().is_power_of_two()
                            || old_chunk.capacity() < CHUNK_SIZE_SMALL.0 as u32))
                    || (old_chunk.meta().len > 0
                        && old_chunk.meta().fragment_checksums.is_empty())
                    || self.append_needs_pending_isolation(chunk_id, &old_chunk, req.offset + req.length) =>
            {
                old_chunk.copy_on_write(
                    data,
                    req,
                    self.allow_to_allocate.load(Ordering::Acquire),
                    &self.allocators,
                )?
            }
            Some(old_chunk) => {
                let mut new_chunk = old_chunk.as_ref().clone();
                new_chunk.append_growing(
                    data,
                    req,
                    &self.allocators,
                    self.allow_to_allocate.load(Ordering::Acquire),
                )?;
                new_chunk
            }
            None => self.write_new_chunk(chunk_id, req, data)?,
        };

        req.out_commit_ver = new_chunk_ver;
        req.out_chain_ver = req.chain_ver;
        req.out_checksum = new_chunk.meta().checksum;
        new_chunk.update_meta(req.deref(), req.is_remove, old_access_timestamp);

        Ok(WritingChunk {
            chunk_id: chunk_id.into(),
            chunk: new_chunk,
            list: self.writing_list.clone(),
            prefix_len: self.prefix_len as _,
            is_remove: req.is_remove,
            commit_succ: false,
        })
    }

    fn append_needs_pending_isolation(&self, chunk_id: &[u8], committed: &Chunk, end: u32) -> bool {
        // A persisted append may already use the committed allocation's spare tail.
        // Even a single-slot append with extent growth disabled must preserve those
        // bytes until the replacement's own WAL batch succeeds.
        let len = committed.meta().len;
        end > len
            && len < committed.capacity()
            && self
                .writing_list
                .get(&chunk_id[..self.prefix_len])
                .is_some_and(|holders| holders.contains_key(chunk_id))
    }

    fn pending_append_tail(
        &self,
        chunk_id: &[u8],
        committed: &Chunk,
        capacity: u32,
    ) -> Option<Position> {
        if committed.meta().len >= capacity
            || !self
                .writing_list
                .get(&chunk_id[..self.prefix_len])
                .is_some_and(|holders| holders.contains_key(chunk_id))
        {
            return None;
        }
        // Readers of a superseded pending append can still use this tail
        // even when the current pending write has a separate one.
        committed.meta().positions().last()
    }

    fn update_inline_chunk(
        &self,
        chunk_id: &[u8],
        req: &mut UpdateReq,
        data: &[u8],
    ) -> Result<Chunk> {
        if req.offset != 0 {
            Err(Error::InvalidArg(format!(
                "inline chunk with offset {} != 0",
                req.offset
            )))
        } else if req.is_truncate || req.is_extend {
            Err(Error::InvalidArg(
                "inline chunk doesn't support truncate".into(),
            ))
        } else if req.length == 0 {
            Err(Error::InvalidArg(
                "inline chunk doesn't support being empty".into(),
            ))
        } else {
            let mut new_chunk = self.allocators.allocate_inline_chunk(
                ChunkOwner::from_chunk_id(chunk_id),
                Size::from(req.length),
            )?;
            if !req.without_checksum {
                let checksum = crc_fast::crc32_iscsi(data);
                if checksum != req.checksum {
                    req.out_checksum_mismatch_source = ChecksumMismatchSource::IncomingWrite as u8;
                    req.out_checksum_mismatch_expected = req.checksum;
                    req.out_checksum_mismatch_actual = checksum;
                    return Err(Error::ChecksumMismatch(format!(
                        "invalid checksum local {:08X} != remote {:08X}",
                        checksum, req.checksum
                    )));
                }
            }
            new_chunk.copy_inline_chunk(data, req.checksum);
            Ok(new_chunk)
        }
    }

    fn write_new_chunk(&self, chunk_id: &[u8], req: &mut UpdateReq, data: &[u8]) -> Result<Chunk> {
        let begin = std::time::Instant::now();
        let size = Size::from(req.offset + req.length);
        let allow = self.allow_to_allocate.load(Ordering::Acquire);
        let owner = ChunkOwner::from_chunk_id(chunk_id);
        let use_64kib_extents = req.uses_64kib_extents();
        let mut new_chunk = if use_64kib_extents {
            self.allocators
                .select_by_size(CHUNK_SIZE_SMALL)?
                .allocate(owner, allow)?
        } else if req.exact_chunk_size {
            self.allocators.allocate_exact(owner, size, allow)?
        } else {
            self.allocators.allocate(owner, size, allow)?
        };
        let latency = std::time::Instant::now().duration_since(begin).as_micros() as _;
        req.allocate_times = 1;
        req.allocate_latency = latency;
        if use_64kib_extents && size > CHUNK_SIZE_SMALL {
            new_chunk.append_growing(data, req, &self.allocators, allow)?;
        } else {
            new_chunk.write_new(data, req)?;
        }

        Ok(new_chunk)
    }

    fn persist_chunks_prepare(
        &self,
        chunks: &[&WritingChunk],
        write_batch: &mut WriteBatch,
    ) -> Result<()> {
        for chunk in chunks {
            chunk.validate_owner()?;
            // update_chunk has finished all data I/O. Only now sample the dirty
            // epoch: cleanup's subsequent syncfs must cover every older epoch.
            if self.use_direct_io_for_wal && !chunk.is_remove && !chunk.meta().is_inline() {
                self.meta_store
                    .add_dirty_chunk_mut(&chunk.chunk_id, write_batch);
            }
            self.meta_store.persist_writing_chunk_mut(
                &chunk.chunk_id,
                chunk.meta(),
                chunk.is_remove,
                write_batch,
            )?;
        }
        Ok(())
    }

    pub fn persist_chunks(
        &self,
        chunks: &[&WritingChunk],
        sync: bool,
        metrics: &mut RocksDBMetrics,
    ) -> Result<()> {
        if chunks.is_empty() {
            return Ok(());
        }

        let begin = std::time::Instant::now();
        let mut write_batch = RocksDB::new_write_batch();
        self.persist_chunks_prepare(chunks, &mut write_batch)?;
        metrics.write_batch_len = write_batch.len() as u64;
        metrics.write_batch_bytes = write_batch.size_in_bytes() as u64;
        let prepare_end = std::time::Instant::now();

        self.meta_store.write(write_batch, sync)?;
        let update_end = std::time::Instant::now();

        self.persist_chunks_finish(chunks)?;
        let finish_end = std::time::Instant::now();

        metrics.persist_prepare_latency = prepare_end.duration_since(begin).as_micros() as _;
        metrics.update_latency = update_end.duration_since(prepare_end).as_micros() as _;
        metrics.persist_finish_latency = finish_end.duration_since(update_end).as_micros() as _;
        Ok(())
    }

    /// Discard an explicitly rejected batch while the caller still owns the
    /// persisted writing handles and holds its per-chunk write locks.
    pub fn discard_chunks(&self, chunks: Vec<WritingChunk>) -> Result<()> {
        self.discard_chunks_with(chunks, |batch| self.meta_store.write(batch, true))
    }

    fn discard_chunks_with(
        &self,
        mut chunks: Vec<WritingChunk>,
        write: impl FnOnce(WriteBatch) -> Result<()>,
    ) -> Result<()> {
        if chunks.is_empty() {
            return Ok(());
        }
        let mut batch = RocksDB::new_write_batch();
        for chunk in &chunks {
            let list = chunk.list.get(&chunk.chunk_id[..chunk.prefix_len as usize]);
            let holder = list.as_ref().and_then(|list| list.get(&chunk.chunk_id));
            if !Arc::ptr_eq(&chunk.list, &self.writing_list)
                || !holder.is_some_and(|h| {
                    !h.abort && h.is_remove == chunk.is_remove && h.chunk.meta() == chunk.meta()
                })
            {
                return Err(Error::InvalidArg(format!(
                    "chunk {} is not the active persisted write",
                    hex::encode_upper(&chunk.chunk_id)
                )));
            }
            self.meta_store
                .remove_writing_chunk_mut(&chunk.chunk_id, &mut batch);
        }
        write(batch)?;
        // Commit and discard both retire the writing holder on drop. A failed
        // WAL deletion instead follows the usual abort path and pins its data.
        for chunk in &mut chunks {
            chunk.commit_succ();
        }
        Ok(())
    }

    fn persist_chunks_finish(&self, chunks: &[&WritingChunk]) -> Result<()> {
        for &chunk in chunks {
            let prefix: Bytes = chunk.chunk_id[..self.prefix_len].into();
            let mut writing_list = self.writing_list.entry(prefix).or_default();
            match writing_list.entry(chunk.chunk_id.clone()) {
                std::collections::hash_map::Entry::Occupied(mut occupied_entry)
                    if occupied_entry.get().abort =>
                {
                    occupied_entry.insert(WritingHolder {
                        chunk: chunk.chunk.clone(),
                        abort: false,
                        is_remove: chunk.is_remove,
                    });
                }
                std::collections::hash_map::Entry::Occupied(occupied_entry) => {
                    return Err(Error::InvalidArg(format!(
                        "chunk {} is in writing ({:?})",
                        hex::encode_upper(&chunk.chunk_id),
                        occupied_entry.get().chunk.meta(),
                    )));
                }
                std::collections::hash_map::Entry::Vacant(vacant_entry) => {
                    vacant_entry.insert(WritingHolder {
                        chunk: chunk.chunk.clone(),
                        abort: false,
                        is_remove: chunk.is_remove,
                    });
                }
            }
        }

        Ok(())
    }

    /// Publish physical ownership after the metadata batch succeeds. Shared blocks
    /// stay committed while old readers continue to pin blocks removed by a move.
    fn publish_positions(
        &self,
        old: Option<&ChunkMeta>,
        new: Option<&ChunkMeta>,
        owner: ChunkOwner,
    ) {
        if let Some(new) = new {
            for pos in new.positions_missing_from(old) {
                self.allocators.mark_alive(pos, owner);
            }
        }
        if let Some(old) = old {
            for pos in old.positions_missing_from(new) {
                self.allocators.mark_deleted(pos, owner);
            }
        }
    }

    pub fn commit_chunk(&self, mut chunk: WritingChunk, sync: bool) -> Result<ChunkArc> {
        chunk.validate_owner()?;
        chunk.set_committed();
        let chunk_id = &chunk.chunk_id;
        let new_chunk: ChunkArc = (&chunk).into();

        if chunk.is_remove {
            let mut entry = self.meta_cache.entry_by_ref(chunk_id);
            match Self::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)? {
                Some(old_chunk) => {
                    self.meta_store.remove(chunk_id, old_chunk.meta(), sync)?;
                    self.publish_positions(Some(old_chunk.meta()), None, old_chunk.owner());
                }
                None => {
                    self.meta_store.remove_writing_chunk(chunk_id, sync)?;
                }
            }
            entry.remove();
            drop(entry);
            chunk.commit_succ();
            return Ok(new_chunk);
        }

        // update rocksdb under lock protection.
        let mut entry = self.meta_cache.entry_by_ref(chunk_id);
        match Self::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)? {
            Some(old_chunk) => {
                self.meta_store
                    .move_chunk(chunk_id, old_chunk.meta(), new_chunk.meta(), sync)?;
                self.publish_positions(
                    Some(old_chunk.meta()),
                    Some(new_chunk.meta()),
                    new_chunk.owner(),
                );
            }
            None => {
                self.meta_store
                    .add_chunk(chunk_id, new_chunk.meta(), sync)?;
                self.publish_positions(None, Some(new_chunk.meta()), new_chunk.owner());
            }
        }
        entry.insert(new_chunk.clone());
        drop(entry);

        chunk.commit_succ();
        Ok(new_chunk)
    }

    fn commit_chunks_prepare<'a>(
        &'a self,
        chunks: &mut Vec<WritingChunk>,
        chunk_ids: &BTreeSet<Bytes>,
        batch: &mut MetaBatch,
    ) -> Result<FastHashMap<Bytes, CacheEntry<'a>>> {
        for chunk in chunks.iter() {
            chunk.validate_owner()?;
        }
        // lock it.
        let mut entries = FastHashMap::with_capacity(chunk_ids.len());
        for chunk_id in chunk_ids {
            let mut entry = self.meta_cache.entry_by_ref(chunk_id);
            Self::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)?;
            entries.insert(chunk_id.clone(), entry);
        }

        for chunk in chunks {
            chunk.set_committed();
            if chunk.is_remove {
                match entries.get_mut(&chunk.chunk_id).unwrap().get() {
                    Some(old_chunk) => {
                        self.meta_store
                            .remove_mut(&chunk.chunk_id, old_chunk.meta(), batch)?
                    }
                    None => self
                        .meta_store
                        .remove_writing_chunk_mut(&chunk.chunk_id, batch.as_write_batch_mut()),
                }
            } else {
                match entries.get_mut(&chunk.chunk_id).unwrap().get() {
                    Some(old_chunk) => self.meta_store.move_chunk_mut(
                        &chunk.chunk_id,
                        old_chunk.meta(),
                        chunk.meta(),
                        true,
                        batch,
                    )?,
                    None => self
                        .meta_store
                        .add_chunk_mut(&chunk.chunk_id, chunk.meta(), batch)?,
                }
            }
        }

        Ok(entries)
    }

    pub fn commit_chunks(
        &self,
        mut chunks: Vec<WritingChunk>,
        sync: bool,
        metrics: &mut RocksDBMetrics,
    ) -> Result<()> {
        let begin = std::time::Instant::now();
        let chunk_ids = chunks
            .iter()
            .map(|c| c.chunk_id.clone())
            .collect::<BTreeSet<_>>();
        if chunk_ids.len() != chunks.len() {
            return Err(Error::InvalidArg("same chunk id in the batch!".into()));
        }

        let mut batch = MetaBatch::new();
        let entries = self.commit_chunks_prepare(&mut chunks, &chunk_ids, &mut batch)?;
        metrics.write_batch_len = batch.len() as u64;
        metrics.write_batch_bytes = batch.size_in_bytes() as u64;
        let prepare_end = std::time::Instant::now();

        self.meta_store.write(batch.finish(), sync)?;
        let update_end = std::time::Instant::now();

        self.commit_chunks_finish(chunks, entries)?;
        let finish_end = std::time::Instant::now();

        metrics.commit_prepare_latency = prepare_end.duration_since(begin).as_micros() as _;
        metrics.update_latency = update_end.duration_since(prepare_end).as_micros() as _;
        metrics.commit_finish_latency = finish_end.duration_since(update_end).as_micros() as _;
        Ok(())
    }

    pub fn commit_chunks_finish(
        &self,
        mut chunks: Vec<WritingChunk>,
        mut entries: FastHashMap<Bytes, CacheEntry>,
    ) -> Result<()> {
        for chunk in &mut chunks {
            chunk.commit_succ();
            let entry = entries.get_mut(&chunk.chunk_id).unwrap();
            let old_chunk = entry.get().as_ref().cloned();
            if chunk.is_remove {
                self.publish_positions(
                    old_chunk.as_ref().map(|c| c.meta()),
                    None,
                    chunk.chunk.owner(),
                );
                entry.remove();
            } else {
                self.publish_positions(
                    old_chunk.as_ref().map(|c| c.meta()),
                    Some(chunk.meta()),
                    chunk.chunk.owner(),
                );
                entry.insert(chunk.deref().into());
            }
        }
        Ok(())
    }

    pub fn persist_and_commit_chunks(
        &self,
        persist_chunks: &[&WritingChunk],
        mut commit_chunks: Vec<WritingChunk>,
        sync: bool,
        metrics: &mut RocksDBMetrics,
    ) -> Result<()> {
        let begin = std::time::Instant::now();
        let chunk_ids = commit_chunks
            .iter()
            .map(|c| c.chunk_id.clone())
            .collect::<BTreeSet<_>>();
        if chunk_ids.len() != commit_chunks.len() {
            return Err(Error::InvalidArg("same chunk id in the batch!".into()));
        }
        let mut batch = MetaBatch::new();
        let entries = self.commit_chunks_prepare(&mut commit_chunks, &chunk_ids, &mut batch)?;
        let commit_prepare_end = std::time::Instant::now();

        // Finishing the MetaBatch flushes its used-size operands; the persist
        // phase only adds WAL records and cannot touch used size.
        let mut write_batch = batch.finish();
        self.persist_chunks_prepare(persist_chunks, &mut write_batch)?;
        metrics.write_batch_len = write_batch.len() as u64;
        metrics.write_batch_bytes = write_batch.size_in_bytes() as u64;
        let persist_prepare_end = std::time::Instant::now();

        self.meta_store.write(write_batch, sync)?;
        let update_end = std::time::Instant::now();

        self.commit_chunks_finish(commit_chunks, entries)?;
        let commit_finish_end = std::time::Instant::now();

        self.persist_chunks_finish(persist_chunks)?;
        let persist_finish_end = std::time::Instant::now();

        metrics.commit_prepare_latency = commit_prepare_end.duration_since(begin).as_micros() as _;
        metrics.persist_prepare_latency = persist_prepare_end
            .duration_since(commit_prepare_end)
            .as_micros() as _;
        metrics.update_latency = update_end.duration_since(persist_prepare_end).as_micros() as _;
        metrics.commit_finish_latency =
            commit_finish_end.duration_since(update_end).as_micros() as _;
        metrics.persist_finish_latency = persist_finish_end
            .duration_since(commit_finish_end)
            .as_micros() as _;

        Ok(())
    }

    pub fn query_uncommitted_chunks(&self, prefix: &[u8]) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let writing_list = self.writing_list.entry(prefix.into()).or_default();
        let mut uncommitted_chunks = Vec::with_capacity(writing_list.len());
        for (chunk_id, holder) in writing_list.iter() {
            uncommitted_chunks.push((chunk_id.clone(), holder.chunk.meta().clone()));
        }
        Ok(uncommitted_chunks)
    }

    /// Discard a namespace's pending writes instead of recovering them by commit.
    ///
    /// Call only after a successful `open`, during exclusive startup recovery,
    /// before normal writes or background maintenance begin. The caller must
    /// explicitly decide that these writes no longer need recovery. Rejecting
    /// active holders is a guard against misuse, not a concurrency guarantee:
    /// `abort` does not distinguish startup entries from writes dropped later.
    /// `prefix` must contain exactly `self.prefix_len` bytes.
    ///
    /// Pending WAL deletions are synced before their holders are released. On
    /// write failure, all holders and their position reservations remain intact.
    /// Independent positions are reclaimed after their last reader is dropped;
    /// positions shared with committed chunks remain occupied. Committed
    /// metadata and dirty markers are preserved, so startup dirty verification
    /// must still run for the remaining data. Returns the number discarded;
    /// an absent or already discarded namespace returns zero.
    pub fn discard_uncommitted_chunks(&self, prefix: &[u8]) -> Result<u64> {
        self.discard_uncommitted_chunks_with(prefix, |batch| self.meta_store.write(batch, true))
    }

    fn discard_uncommitted_chunks_with(
        &self,
        prefix: &[u8],
        write: impl FnOnce(WriteBatch) -> Result<()>,
    ) -> Result<u64> {
        if prefix.len() != self.prefix_len {
            return Err(Error::InvalidArg(format!(
                "prefix.len() != prefix len: {prefix:?}, {}",
                self.prefix_len
            )));
        }
        let entry = match self.writing_list.entry(prefix.into()) {
            dashmap::Entry::Occupied(entry) => entry,
            dashmap::Entry::Vacant(_) => return Ok(0),
        };
        let mut batch = RocksDB::new_write_batch();
        for (chunk_id, holder) in entry.get() {
            if !holder.abort {
                return Err(Error::InvalidArg(format!(
                    "cannot discard chunk {} while it is in writing",
                    hex::encode_upper(chunk_id)
                )));
            }
            self.meta_store
                .remove_writing_chunk_mut(chunk_id, &mut batch);
        }
        let count = entry.get().len() as u64;
        if count != 0 {
            write(batch)?;
        }
        // Successful open already removed temporary recovery mappings. Dropping
        // holders handles independent and shared positions without mark_deleted.
        drop(entry.remove());
        Ok(count)
    }

    pub fn handle_uncommitted_chunks(
        &self,
        prefix: &[u8],
        chain_ver: u32,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let mut writing_list = self.writing_list.entry(prefix.into()).or_default();

        let mut chunks = Vec::with_capacity(writing_list.len());
        let mut uncommitted_chunks = Vec::with_capacity(writing_list.len());
        // commit it!
        for (chunk_id, holder) in writing_list.iter_mut() {
            holder.chunk.set_chain_ver(chain_ver);
            let chunk = holder.chunk.clone();
            chunks.push(WritingChunk {
                chunk_id: chunk_id.clone(),
                chunk,
                list: self.writing_list.clone(),
                prefix_len: self.prefix_len as _,
                is_remove: holder.is_remove,
                commit_succ: false,
            });
            uncommitted_chunks.push((chunk_id.clone(), holder.chunk.meta().clone()));
        }
        drop(writing_list);
        self.commit_chunks(chunks, false, &mut Default::default())?;
        Ok(uncommitted_chunks)
    }

    /// The request that prepared a pending write of this chunk, if there is one.
    pub fn pending_request(&self, chunk_id: &[u8]) -> Option<PendingRequest> {
        let prefix = chunk_id.get(..self.prefix_len)?;
        let writing_list = self.writing_list.get(prefix)?;
        writing_list
            .get(chunk_id)
            .map(|holder| PendingRequest::from(holder.chunk.meta()))
    }

    /// All aborted writes prepared by the same request as the pending write of
    /// `chunk_id`, in ascending order of their IDs. A batch is committed atomically, so its
    /// members have to be resolved together. Writes without a request identity
    /// cannot be grouped and only return the chunk itself. Returns an empty list
    /// if the chunk has no aborted write.
    pub fn pending_batch(&self, chunk_id: &[u8]) -> Vec<(Bytes, ChunkMeta)> {
        let Some(writing_list) = chunk_id
            .get(..self.prefix_len)
            .and_then(|prefix| self.writing_list.get(prefix))
        else {
            return Vec::new();
        };
        let Some(holder) = writing_list.get(chunk_id).filter(|holder| holder.abort) else {
            return Vec::new();
        };
        let request = PendingRequest::from(holder.chunk.meta());
        if !request.is_identified() {
            return vec![(chunk_id.into(), holder.chunk.meta().clone())];
        }
        let mut chunks: Vec<_> = writing_list
            .iter()
            .filter(|(_, holder)| {
                holder.abort && PendingRequest::from(holder.chunk.meta()) == request
            })
            .map(|(chunk_id, holder)| (chunk_id.clone(), holder.chunk.meta().clone()))
            .collect();
        chunks.sort_unstable_by(|(a, _), (b, _)| a.cmp(b));
        chunks
    }

    /// Take over an aborted write that is already persisted, so that it can be
    /// committed. Dropping the returned handle without committing it leaves the
    /// write pending, as before. Returns `None` if the chunk has no pending write.
    ///
    /// The caller must hold the exclusive write lock of the chunk.
    pub fn reopen_pending_chunk(&self, chunk_id: &[u8]) -> Result<Option<WritingChunk>> {
        if chunk_id.len() < self.prefix_len {
            return Err(Error::InvalidArg(format!(
                "chunk id {:?} is too short for prefix {}",
                chunk_id, self.prefix_len
            )));
        }
        // Look up the committed chunk before locking the writing list.
        let committed_ver = self.get(chunk_id)?.map(|chunk| chunk.meta().chunk_ver);
        let Some(mut writing_list) = self.writing_list.get_mut(&chunk_id[..self.prefix_len]) else {
            return Ok(None);
        };
        let Some(holder) = writing_list.get_mut(chunk_id) else {
            return Ok(None);
        };
        if !holder.abort {
            return Err(Error::InvalidArg(format!(
                "chunk {} is in writing ({:?})",
                hex::encode_upper(chunk_id),
                holder.chunk.meta(),
            )));
        }
        // Removing an absent chunk is a no-op whatever its version is.
        let pending_ver = holder.chunk.meta().chunk_ver;
        let absent_remove = holder.is_remove && committed_ver.is_none();
        if !absent_remove && pending_ver != committed_ver.unwrap_or(0) + 1 {
            return Err(Error::InvalidArg(format!(
                "pending version {} of chunk {} does not follow committed version {:?}",
                pending_ver,
                hex::encode_upper(chunk_id),
                committed_ver,
            )));
        }
        holder.abort = false;
        Ok(Some(WritingChunk {
            chunk_id: chunk_id.into(),
            chunk: holder.chunk.clone(),
            list: self.writing_list.clone(),
            prefix_len: self.prefix_len as _,
            is_remove: holder.is_remove,
            commit_succ: false,
        }))
    }

    /// Query chunks within a single range [begin, end) with a maximum count limit.
    /// Bounds and returned IDs are original application IDs, including the namespace.
    /// Each range must stay within one namespace and one encoding region. IDs whose
    /// first byte after `prefix_len` is >= 0x80 use ascending byte order; lower IDs
    /// retain legacy scan order. A range ending exactly at the 0x80 boundary is
    /// allowed for the legacy region. Crossing regions returns `InvalidArg`.
    ///
    /// `access_timestamp` values are merged from the separate
    /// ACCESS_TIMESTAMP_KEY_PREFIX inside `meta_store.query_chunks`.
    pub fn query_chunks(
        &self,
        begin: impl AsRef<[u8]>,
        end: impl AsRef<[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let mut chunks = self.meta_store.query_chunks(begin, end, max_count)?;
        for (_, meta) in &mut chunks {
            meta.set_default_etag_if_need();
        }
        Ok(chunks)
    }

    /// Merge committed chunks from `(engine, namespace_prefix)` sources.
    ///
    /// `begin` and `end` exclude the namespace and define `[begin, end)`. Both
    /// must be nonempty and start with a byte >= 0x80. All engines must use the
    /// same `prefix_len`, and each prefix must have exactly that length. These
    /// requirements are checked even for a zero limit or an empty range. Empty
    /// bounds do not represent an unbounded range.
    ///
    /// Returns at most `max_count` entries in ascending namespace-relative ID
    /// order, with full original IDs and the same metadata as `query_chunks`.
    /// Equal suffixes are all retained, ordered by input source index. Repeated
    /// sources likewise produce repeated results. Valid `begin >= end`, zero
    /// limits and empty source lists return no entries.
    ///
    /// Each source uses its own snapshot for metadata and access counters; there
    /// is no atomic snapshot across databases. Any read error fails the call.
    /// The merge uses O(K + N) memory and O(K + N log K) comparisons for K sources
    /// and N results, without fetching `max_count` metadata records per source.
    ///
    /// If a limit splits equal suffixes, resuming at the last suffix plus `[0]`
    /// skips its remaining duplicates. This API does not provide a merge cursor.
    pub fn merge_query_chunks(
        sources: &[(&Engine, &[u8])],
        begin: impl AsRef<[u8]>,
        end: impl AsRef<[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let stores: Vec<_> = sources
            .iter()
            .map(|(engine, prefix)| (engine.meta_store.as_ref(), *prefix))
            .collect();
        let mut chunks =
            MetaStore::merge_query_chunks(&stores, begin.as_ref(), end.as_ref(), max_count)?;
        for (_, meta) in &mut chunks {
            meta.set_default_etag_if_need();
        }
        Ok(chunks)
    }

    /// Query chunks across multiple ranges in the same snapshot to ensure consistency.
    /// Each range is specified as (begin, end, max_count) and results are returned
    /// in the same order as the input ranges.
    ///
    /// This method ensures that all queries are performed against the same database
    /// snapshot, providing a consistent view of the data across all ranges.
    /// A range with `end` equal to `begin` followed by one zero byte performs an
    /// exact point lookup on the shared iterator for any positive `max_count`.
    /// For a valid range, a missing point key or zero count produces an empty result.
    ///
    /// # Arguments
    /// * `ranges` - A slice of tuples, each containing (begin, end, max_count)
    ///
    /// # Returns
    /// A vector where each element corresponds to the query results for the respective
    /// input range. Each inner vector uses the ordering documented by `query_chunks`.
    /// Different ranges may use different regions, but a single invalid range fails
    /// the entire batch, including when that range has a zero count limit.
    ///
    /// # Example
    /// ```rust,ignore
    /// let ranges = vec![
    ///     (b"a".as_slice(), b"b".as_slice(), 10u64),
    ///     (b"c".as_slice(), b"d".as_slice(), 5u64),
    /// ];
    /// let results = engine.batch_query_chunks(&ranges)?;
    /// // results[0] contains up to 10 chunks from range [a, b)
    /// // results[1] contains up to 5 chunks from range [c, d)
    /// ```
    pub fn batch_query_chunks<'a>(
        &self,
        ranges: impl IntoIterator<Item = (&'a [u8], &'a [u8], u64)> + 'a,
    ) -> Result<Vec<Vec<(Bytes, ChunkMeta)>>> {
        let mut results = self.meta_store.batch_query_chunks(ranges)?;

        // Apply etag handling for all results.
        // Note: access_timestamps are already loaded (merged from the separate
        // ACCESS_TIMESTAMP_KEY_PREFIX) inside meta_store.batch_query_chunks ->
        // query_chunks_from_iterator -> load_access_timestamps.
        for chunks in &mut results {
            for (_, meta) in chunks {
                meta.set_default_etag_if_need();
            }
        }

        Ok(results)
    }

    /// Read a fresh, coordinated page of committed and writing metadata for resync.
    ///
    /// `prefix` must contain exactly `self.prefix_len` bytes. Entry IDs and
    /// `ChunkId` boundaries exclude that prefix, so boundaries can be passed to
    /// a replica with a different namespace prefix. IDs follow
    /// [`compare_sync_chunk_ids`], the marker-dependent committed-key order.
    ///
    /// The page completely covers `[begin, covered_end)` in this call's view.
    /// `max_committed` must be positive and limits only committed entries: writing
    /// entries, including aborted writes and pending deletions, can increase the
    /// result count beyond this limit. Writing metadata overrides committed
    /// metadata with the same ID. The next committed ID supplies the exclusive
    /// boundary and is left, together with its writing metadata, for the next page.
    ///
    /// Each call walks the namespace's writing list and may temporarily copy
    /// O(W) IDs and compact metadata. No lock, iterator or snapshot survives the
    /// call. Retries and later pages can see different data or boundaries;
    /// replication must handle subsequent changes in already covered intervals.
    pub fn query_sync_chunk_page(
        &self,
        prefix: &[u8],
        begin: &SyncChunkBoundary,
        upper_bound: &SyncChunkBoundary,
        max_committed: u64,
    ) -> Result<SyncChunkPage> {
        self.meta_store
            .validate_sync_chunk_page(prefix, begin, upper_bound, max_committed)?;
        if begin == upper_bound {
            return Ok(SyncChunkPage {
                entries: Vec::new(),
                covered_end: upper_bound.clone(),
                reached_upper_bound: true,
            });
        }

        let (writing, mut it) = self.capture_sync_chunk_page(
            prefix,
            begin,
            upper_bound,
            max_committed,
            #[cfg(test)]
            || {},
        )?;
        self.finish_sync_chunk_page(&mut it, writing, prefix, begin, upper_bound, max_committed)
    }

    fn capture_sync_chunk_page(
        &self,
        prefix: &[u8],
        begin: &SyncChunkBoundary,
        upper_bound: &SyncChunkBoundary,
        max_committed: u64,
        #[cfg(test)] after_view_created: impl FnOnce(),
    ) -> Result<(FastHashMap<Bytes, SyncChunkMeta>, RocksDBIterator<'_>)> {
        // Even an absent namespace needs the shard guard until the iterator has
        // been created and sought. A commit publishes RocksDB before removing
        // its writing entry; holding this guard bridges the two representations.
        let writing_entry = self.writing_list.entry(prefix.into());
        let mut writing = FastHashMap::new();
        if let dashmap::Entry::Occupied(occupied) = &writing_entry {
            for (chunk_id, holder) in occupied.get().iter() {
                let id = &chunk_id[prefix.len()..];
                if !begin.cmp_chunk_id(id).is_gt() && upper_bound.cmp_chunk_id(id).is_gt() {
                    writing.insert(id.into(), SyncChunkMeta::from(holder.chunk.meta()));
                }
            }
        }
        let it = self
            .meta_store
            .sync_chunk_iterator(prefix, begin, max_committed)?;
        #[cfg(test)]
        after_view_created();
        drop(writing_entry);
        Ok((writing, it))
    }

    fn finish_sync_chunk_page(
        &self,
        it: &mut RocksDBIterator<'_>,
        writing: FastHashMap<Bytes, SyncChunkMeta>,
        prefix: &[u8],
        begin: &SyncChunkBoundary,
        upper_bound: &SyncChunkBoundary,
        max_committed: u64,
    ) -> Result<SyncChunkPage> {
        let mut page = self.meta_store.query_sync_chunk_page_from_iterator(
            it,
            prefix,
            begin,
            upper_bound,
            max_committed,
        )?;
        let mut entries: FastHashMap<_, _> = page.entries.into_iter().collect();
        for (id, meta) in writing {
            if page.covered_end.cmp_chunk_id(&id).is_gt() {
                entries.insert(id, meta);
            }
        }
        page.entries = entries.into_iter().collect();
        page.entries
            .sort_unstable_by(|(left, _), (right, _)| compare_sync_chunk_ids(left, right));
        Ok(page)
    }

    /// List up to `max_count` records from one namespace in committed-key order.
    /// An empty `begin` starts the scan. Otherwise `begin` is an inclusive full ID
    /// with the given namespace prefix, as returned in the results. To read pages of
    /// N records below the result limit, request N + 1 and resume with the first unconsumed ID.
    /// A zero limit returns an empty page after validating the prefix and cursor. A request
    /// may ask for up to u32::MAX records, but a result over 2^22 distinct IDs fails.
    /// Use smaller pages for larger namespaces.
    ///
    /// Each call uses a fresh view. As in [`Self::query_all_chunks`], pending entries
    /// (including pending deletions and aborted writes) override committed records.
    /// Metadata retains the extent layout and capacity. Inline chunks keep their inline
    /// status but omit their contents; fragment checksums are omitted for all chunks.
    pub fn query_chunk_metadata_page(
        &self,
        prefix: &[u8],
        begin: &[u8],
        max_count: u32,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        self.query_chunk_metadata_page_with_limit(
            prefix,
            begin,
            max_count,
            MAX_CHUNK_METADATA_RESULTS,
        )
    }

    fn query_chunk_metadata_page_with_limit(
        &self,
        prefix: &[u8],
        begin: &[u8],
        max_count: u32,
        result_limit: u32,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        self.meta_store.check_prefix(prefix)?;
        let full_begin = if begin.is_empty() { prefix } else { begin };
        let begin_id = full_begin.strip_prefix(prefix).ok_or_else(|| {
            Error::InvalidArg("metadata page begin must include the namespace prefix".into())
        })?;
        if max_count == 0 {
            return Ok(Vec::new());
        }
        let requested = max_count as usize;
        let capacity = max_count.min(result_limit) as usize;
        let too_large = || {
            Error::InvalidArg(format!(
                "chunk metadata exceeds {result_limit} IDs; use pagination"
            ))
        };

        let mut pending = BTreeMap::new();
        let mut it = {
            // Capture both views under the shard lock so a concurrent commit cannot disappear.
            let writing = self.writing_list.entry(prefix.into());
            let it = self
                .meta_store
                .chunk_meta_iterator(full_begin, u64::from(max_count))?;
            if let dashmap::Entry::Occupied(list) = &writing {
                for (id, holder) in list.get() {
                    let suffix = &id[prefix.len()..];
                    if compare_sync_chunk_ids(suffix, begin_id).is_lt() {
                        continue;
                    }
                    if pending.len() == capacity && requested > capacity {
                        return Err(too_large());
                    }
                    // Keep the smallest eligible pending IDs for a bounded page.
                    let key = MetaKey::encoded_chunk_id(suffix, 0).collect::<Bytes>();
                    if pending.len() == capacity {
                        if key >= *pending.last_key_value().unwrap().0 {
                            continue;
                        }
                        pending.pop_last();
                    }
                    pending.insert(key, (id.clone(), holder.chunk.meta().for_metadata_page()));
                }
            }
            it
        };

        // Merge in scan order. pending and rows contain disjoint IDs and together
        // never exceed capacity. An overlapping pending record replaces the committed one.
        let prefix_key = MetaKey::chunk_meta_key(prefix, self.prefix_len);
        let mut rows = Vec::new();
        while rows.len() < requested {
            let Some(key) = it.key() else { break };
            let Some(suffix) = key.strip_prefix(prefix_key.as_ref()) else {
                break;
            };
            if let Some((pending_key, _)) = pending.first_key_value() {
                let order = pending_key.as_slice().cmp(suffix);
                if !order.is_gt() {
                    if order.is_eq() {
                        it.next();
                    }
                    rows.push(pending.pop_first().unwrap().1);
                    continue;
                }
            }
            if rows.len() + pending.len() == capacity {
                if requested > capacity {
                    return Err(too_large());
                }
                // This committed key precedes the last pending ID in the bounded page.
                pending.pop_last();
            }
            let id = MetaKey::parse_chunk_meta_key(key, self.prefix_len);
            let value = it.value().unwrap();
            let mut meta: ChunkMeta = derse::Deserialize::deserialize(value).map_err(|e| {
                Error::deserialize_err("ChunkMeta", "query_chunk_metadata_page", value, e)
            })?;
            meta.inline_data = None;
            meta.fragment_checksums = Default::default();
            meta.set_default_etag_if_need();
            rows.push((id, meta));
            it.next();
        }
        it.status()?;
        rows.extend(pending.into_values());
        self.meta_store.merge_access_timestamps(
            rows.iter_mut().filter(|(_, meta)| !meta.uncommitted),
            &mut it,
        )?;
        Ok(rows)
    }

    // returns an unordered list of chunks (including chunks being written).
    pub fn query_all_chunks(&self, prefix: &[u8]) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let (mut writing_list, mut it) = match self.writing_list.entry(prefix.into()) {
            dashmap::Entry::Occupied(occupied_entry) => {
                let mut map = FastHashMap::new();
                for (chunk_id, holder) in occupied_entry.get() {
                    map.insert(chunk_id.clone(), holder.chunk.meta().clone());
                }
                (map, self.meta_store.iterator())
            }
            dashmap::Entry::Vacant(_) => (Default::default(), self.meta_store.iterator()),
        };

        let mut chunks =
            self.meta_store
                .query_chunks_by_prefix_from_iterator(&mut it, prefix, u64::MAX)?;
        for (chunk_id, meta) in &mut chunks {
            meta.set_default_etag_if_need();
            if let Some(writing) = writing_list.remove(chunk_id) {
                *meta = writing;
            }
        }
        chunks.extend(writing_list);
        Ok(chunks)
    }

    /// Query chunks by timestamp range.
    ///
    /// **Note:** The returned `access_timestamp` values come only from the
    /// serialized `ChunkMeta` in the timestamp index.  Updates written to the
    /// separate ACCESS_TIMESTAMP_KEY_PREFIX (via `batch_get`) are **not**
    /// merged here.  See `MetaStore::query_chunks_by_timestamp` for details.
    pub fn query_chunks_by_timestamp(
        &self,
        prefix: &[u8],
        begin: u64,
        end: u64,
        last_chunk_id: Option<&[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let mut chunks = self.meta_store.query_chunks_by_timestamp(
            prefix,
            begin,
            end,
            last_chunk_id,
            max_count,
        )?;
        for (_, meta) in &mut chunks {
            meta.set_default_etag_if_need();
        }
        Ok(chunks)
    }

    fn collect_aborted_chunk_ids(&self, prefix: &[u8], max_count: u64) -> Result<BTreeSet<Bytes>> {
        let mut ids = BTreeSet::new();
        let mut visit = |map: &FastHashMap<Bytes, WritingHolder>| -> Result<()> {
            for (chunk_id, holder) in map.iter() {
                if !chunk_id.starts_with(prefix) {
                    continue;
                }
                if !holder.abort {
                    return Err(Error::InvalidArg(format!(
                        "chunk {} is in writing",
                        hex::encode_upper(chunk_id),
                    )));
                }
                // Each committed deletion consumes one slot and displaces at most
                // one candidate. The smallest max_count pending IDs always suffice.
                if ids.len() as u64 == max_count {
                    if ids.last().is_none_or(|last| chunk_id >= last) {
                        continue;
                    }
                    ids.pop_last();
                }
                ids.insert(chunk_id.clone());
            }
            Ok(())
        };

        if prefix.len() >= self.prefix_len {
            if let Some(map) = self.writing_list.get(&prefix[..self.prefix_len]) {
                visit(&map)?;
            }
        } else {
            for entry in self.writing_list.iter() {
                if entry.key().starts_with(prefix) {
                    visit(entry.value())?;
                }
            }
        }
        Ok(ids)
    }

    /// Release holders only after their WAL deletions have been synced.
    fn prune_aborted_uncommitted(&self, chunk_ids: &[Bytes]) {
        let mut removed = Vec::new();
        for group in chunk_ids.chunk_by(|a, b| a[..self.prefix_len] == b[..self.prefix_len]) {
            let ns = &group[0][..self.prefix_len];
            let Some(mut map) = self.writing_list.get_mut(ns) else {
                continue;
            };
            for id in group {
                if map.get(id).is_some_and(|holder| holder.abort) {
                    removed.extend(map.remove(id));
                }
            }
            let empty = map.is_empty();
            drop(map);
            // Releasing the last reference may free extents. Do this outside the shard lock.
            removed.clear();
            if empty {
                self.writing_list.remove_if(ns, |_, map| map.is_empty());
            }
        }
    }

    /// Remove up to `max_count` matching chunks and return the number of IDs selected for deletion.
    ///
    /// Callers must keep writes and recovery for the target prefix stopped throughout
    /// the call. The active-write check only sees writes persisted via `persist_chunks`.
    pub fn batch_remove(&self, prefix: impl AsRef<[u8]>, max_count: u64) -> Result<u64> {
        const BATCH_SIZE: u64 = 4096;
        if max_count == 0 {
            return Ok(0);
        }
        let prefix = prefix.as_ref();
        let mut pending = self.collect_aborted_chunk_ids(prefix, max_count)?;
        let mut count = 0;
        let mut start = Vec::new();
        while count < max_count {
            let limit = (max_count - count).min(BATCH_SIZE);
            // Drop the iterator before deleting so it does not pin SSTs across batches.
            let mut chunk_ids = {
                let mut it = self.meta_store.iterator_with_max_count(limit);
                self.meta_store
                    .query_chunk_ids_by_prefix_from_iterator(&mut it, prefix, &start, limit)?
            };
            let Some(last_id) = chunk_ids.last() else {
                break;
            };
            let batch_count = chunk_ids.len() as u64;
            // Capture the last key in database order before sorting IDs for locks.
            let last_key = MetaKey::chunk_meta_key(last_id, self.prefix_len);
            start.clear();
            start.extend_from_slice(last_key.as_ref());
            // The smallest key strictly greater than the last key is its 0x00 extension.
            start.push(0);
            self.remove_chunk_batch(&mut chunk_ids)?;
            if !pending.is_empty() {
                // A committed ID may have a pending overwrite outside the bounded set.
                self.prune_aborted_uncommitted(&chunk_ids);
                for id in &chunk_ids {
                    pending.remove(id);
                }
            }
            count += batch_count;
            if batch_count < limit {
                break;
            }
        }
        // The committed scan is exhausted if budget remains. These IDs only have
        // WAL records, so no metadata lookup or cache entry lock is needed.
        let mut pending = pending.into_iter();
        while count < max_count && pending.len() != 0 {
            let limit = (max_count - count).min(BATCH_SIZE) as usize;
            let ids: Vec<_> = pending.by_ref().take(limit).collect();
            let mut batch = RocksDB::new_write_batch();
            for id in &ids {
                self.meta_store.remove_writing_chunk_mut(id, &mut batch);
            }
            self.meta_store.write(batch, true)?;
            self.prune_aborted_uncommitted(&ids);
            count += ids.len() as u64;
        }
        Ok(count)
    }

    fn remove_chunk_batch(&self, chunk_ids: &mut [Bytes]) -> Result<()> {
        chunk_ids.sort(); // acquire locks in sequence to avoid deadlocks.

        let mut meta_batch = MetaBatch::new();
        let mut entries = Vec::with_capacity(chunk_ids.len());
        for chunk_id in chunk_ids.iter() {
            let mut entry = self.meta_cache.entry_by_ref(chunk_id);
            match Self::get_with_entry(chunk_id, &mut entry, &self.meta_store, &self.allocators)? {
                Some(chunk) => {
                    self.meta_store
                        .remove_mut(chunk_id, chunk.meta(), &mut meta_batch)?;
                }
                None => {
                    // The committed version is already gone. Still retire any pending WAL.
                    self.meta_store
                        .remove_writing_chunk_mut(chunk_id, meta_batch.as_write_batch_mut());
                }
            }
            entries.push(entry);
        }

        self.meta_store.write(meta_batch.finish(), true)?;

        for mut entry in entries {
            if let Some(old_chunk) = entry.get() {
                self.publish_positions(
                    Some(old_chunk.meta()),
                    None,
                    ChunkOwner::from_chunk_id(entry.key()),
                );
            }
            entry.remove();
        }
        Ok(())
    }

    /// Ensure all metadata migrations, including the fixed V6 key encoding, are complete.
    pub fn upgrade_version(&self) -> Result<()> {
        self.meta_store.upgrade_version()
    }

    /// Start the background worker for generating fragment checksums.
    /// This function is reentrant - calling it multiple times is safe.
    pub fn start_backfill_worker(&self) {
        let mut worker_guard = self.backfill_worker.lock().unwrap();
        if !worker_guard.stopped() {
            // Worker is already running.
            return;
        }

        let backfill_worker = BackfillWorker {
            meta_store: self.meta_store.clone(),
            meta_cache: self.meta_cache.clone(),
            allocators: self.allocators.clone(),
            backfill_state: self.backfill_state.clone(),
        };
        *worker_guard = WorkerBuilder::default()
            .name("BackfillWorker".into())
            .spawn(move |stopping| backfill_worker.backfill_worker_task(stopping));
        tracing::info!("started backfill worker for fragment checksums");
    }

    /// Stop the background worker for generating fragment checksums.
    /// This function is reentrant - calling it multiple times is safe.
    pub fn stop_backfill_worker(&self) {
        let mut worker_guard = self.backfill_worker.lock().unwrap();
        worker_guard.stop_and_join();
        tracing::info!("stopped backfill worker for fragment checksums");
    }

    /// Query the current status of the backfill operation.
    pub fn query_backfill_status(&self) -> BackfillStatus {
        let is_running = {
            let worker_guard = self.backfill_worker.lock().unwrap();
            !worker_guard.stopped()
        };
        self.backfill_state.status(is_running)
    }

    /// Sync all filesystem metadata and clear dirty chunk entries.
    ///
    /// Switch dirty epochs before `syncfs`, then clear only older epochs.
    /// Foreground writes and other cleanups can continue without a write lock.
    /// The caller guarantees startup recovery completes before cleanup begins.
    ///
    /// Returns distinct chunk IDs whose old markers were visited. They may
    /// still have newer dirty markers; concurrent cleanup counts can overlap.
    pub fn sync_and_clear_dirty_chunks(&self) -> Result<u64> {
        let count = self
            .meta_store
            .sync_and_clear_dirty_chunks(|| self.allocators.syncfs())?;
        tracing::info!("synced and cleared {} dirty chunks", count);
        Ok(count)
    }

    /// Check dirty chunks on engine load and verify data integrity.
    /// Verify and clear all dirty chunks during engine startup.
    ///
    /// # Arguments
    /// * `force_verify` - If true, always read and verify checksum even without unwritten extents
    ///
    /// For each dirty chunk (extent metadata may not be persisted):
    /// 1. Check both committed and pending versions using FIEMAP
    /// 2. If unwritten extents, read raw data from block device
    /// 3. If no unwritten extents, read data from file normally (or skip if !force_verify)
    /// 4. Verify data using CRC32C checksum
    /// 5. Clear dirty flag for successfully verified chunks
    ///
    /// Returns Ok(()) if all dirty chunks were verified successfully and their dirty flags cleared.
    /// Returns Err if any dirty chunk fails verification (read error or checksum mismatch).
    /// Call during startup, before allowing foreground operations or background
    /// maintenance. Repeated checks also require exclusive access from callers.
    pub fn check_dirty_chunks_on_load(&self, force_verify: bool) -> Result<()> {
        let chunk_ids = self.meta_store.query_dirty_chunks()?;
        let count = chunk_ids.len();
        for chunk_id in chunk_ids {
            let committed = self.get(&chunk_id)?;
            // The dirty key covers data persisted before commit as well. Pin
            // that version and release the writing-list lock before doing I/O.
            let pending = self
                .writing_list
                .get(&chunk_id[..self.prefix_len])
                .and_then(|list| list.get(&chunk_id).map(|holder| holder.chunk.clone()));

            // Even if both versions share a position, their logical lengths and
            // checksums may differ after an in-place append or truncate. Restoring
            // the first version can mark their shared extent as written, so the
            // second version must not skip its checksum based on that new state.
            let shared_position =
                committed
                    .as_deref()
                    .zip(pending.as_ref())
                    .is_some_and(|(old, new)| {
                        old.meta()
                            .positions()
                            .any(|pos| new.meta().contains_position(pos))
                    });
            for chunk in committed.as_deref().into_iter().chain(pending.as_ref()) {
                if !chunk.is_inline() && chunk.meta().len != 0 {
                    chunk.verify_data(&chunk_id, force_verify || shared_position)?;
                }
            }
        }

        self.sync_and_clear_dirty_chunks()?;

        tracing::info!("dirty chunk check complete: {} chunks verified", count);

        Ok(())
    }

    /// Count the number of dirty chunks.
    pub fn count_dirty_chunks(&self) -> Result<u64> {
        self.meta_store.count_dirty_chunks()
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        self.stop_and_join();
    }
}

impl std::fmt::Debug for Engine {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Engine").finish()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::Arc;

    #[test]
    fn test_discard_uncommitted_write_failure_keeps_pending_reserved() {
        let dir = tempfile::tempdir().unwrap();
        let mut config = EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();
        let id = b"pchunk";
        let data = vec![7; 8192];
        let mut req = UpdateReq {
            data: data.as_ptr() as _,
            length: data.len() as _,
            without_checksum: true,
            use_normal_fd: true,
            ..Default::default()
        };
        let pending = engine.update_chunk(id, &mut req).unwrap();
        let meta = pending.meta().clone();
        engine
            .persist_chunks(&[&pending], true, &mut Default::default())
            .unwrap();
        // A rejected foreground operation consumes its handle even if deleting
        // the WAL fails. Its pending data must still be recoverable on reopen.
        let error = Error::RocksDBError("injected discard write failure".into());
        let used = engine.used_size();
        let result = engine.discard_chunks_with(vec![pending], |batch| {
            assert_eq!(batch.len(), 1);
            Err(error.clone())
        });
        assert_eq!(result, Err(error.clone()));
        let after = engine.used_size();
        assert_eq!(
            after.allocated_size - after.reserved_size,
            used.allocated_size - used.reserved_size
        );
        assert_eq!(after.position_count, used.position_count);
        assert_eq!(
            engine.query_uncommitted_chunks(b"p").unwrap(),
            vec![(Bytes::from(id.as_slice()), meta.clone())]
        );
        drop(engine);

        config.create = false;
        let engine = Engine::open(&config).unwrap();
        let used = engine.used_size();
        let key = MetaKey::writing_chunk_key(id);
        let read_wal = || {
            let mut it = engine.meta_store.iterator();
            it.seek(&key).unwrap();
            (it.key() == Some(key.as_ref())).then(|| it.value().unwrap().to_vec())
        };
        let wal = read_wal().unwrap();
        let result = engine.discard_uncommitted_chunks_with(b"p", |batch| {
            assert_eq!(batch.len(), 1);
            Err(error.clone())
        });
        assert_eq!(result, Err(error));
        assert_eq!(engine.used_size(), used);
        assert_eq!(read_wal().unwrap(), wal);
        assert_eq!(
            engine.query_uncommitted_chunks(b"p").unwrap(),
            vec![(Bytes::from(id.as_slice()), meta.clone())]
        );
        let probe = engine.update_chunk(b"pprobe", &mut req).unwrap();
        assert_ne!(probe.meta().pos, meta.pos);
        drop(probe);

        assert_eq!(engine.discard_uncommitted_chunks(b"p").unwrap(), 1);
        assert_eq!(read_wal(), None);
        assert!(!engine.writing_list.contains_key(b"p".as_slice()));
        let used = engine.used_size();
        assert_eq!(used.allocated_size, used.reserved_size);
    }

    #[test]
    fn test_update_latencies_inline_and_metadata() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();

        let mut invalid_req = UpdateReq::default();
        assert!(matches!(
            engine.update_chunk(b"", &mut invalid_req),
            Err(Error::InvalidArg(_))
        ));
        assert_eq!(invalid_req.meta_lock_times, 0);
        assert_eq!(invalid_req.meta_lookup_times, 0);
        assert_eq!(invalid_req.allocate_times, 0);
        assert_eq!(invalid_req.pread_times, 0);
        assert_eq!(invalid_req.pwrite_times, 0);

        let chunk_id = b"inline".as_slice();
        let data = b"hello";
        let mut req = UpdateReq {
            inline_chunk: true,
            without_checksum: true,
            data: data.as_ptr() as _,
            length: data.len() as _,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap();
        assert_eq!(req.meta_lock_times, 1);
        assert_eq!(req.meta_lookup_times, 1);
        assert_eq!(req.allocate_times, 0);
        assert_eq!(req.pread_times, 0);
        assert_eq!(req.pwrite_times, 0);

        // Metadata is timed both with a cached entry and after loading it from RocksDB.
        for evict in [false, true] {
            assert!(engine.meta_cache.get(chunk_id).is_some());
            if evict {
                assert!(engine.meta_cache.remove(chunk_id).is_some());
            }
            let mut req = UpdateReq {
                is_remove: true,
                ..Default::default()
            };
            let writing = engine.update_chunk(chunk_id, &mut req).unwrap();
            assert_eq!(writing.meta().len, data.len() as u32);
            assert_eq!(req.meta_lock_times, 1);
            assert_eq!(req.meta_lookup_times, 1);
            assert_eq!(req.allocate_times, 0);
            assert_eq!(req.pread_times, 0);
            assert_eq!(req.pwrite_times, 0);
        }
    }

    #[test]
    fn test_update_latencies_data_paths() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        })
        .unwrap();
        let chunk_id = b"chunk";
        let data = b"abc";
        let mut req = UpdateReq {
            data: data.as_ptr() as _,
            length: data.len() as _,
            checksum: crc32c::crc32c(data),
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap();
        assert_eq!(req.allocate_times, 1);
        assert_eq!(req.pread_times, 0);
        assert_eq!(req.pwrite_times, 1);

        let data = b"def";
        let mut req = UpdateReq {
            data: data.as_ptr() as _,
            length: data.len() as _,
            offset: 3,
            checksum: crc32c::crc32c(data),
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap();
        assert_eq!(req.allocate_times, 0);
        assert_eq!(req.pread_times, 1);
        assert_eq!(req.pwrite_times, 1);

        let mut req = UpdateReq {
            is_truncate: true,
            offset: 4,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap();
        assert_eq!(req.allocate_times, 1);
        assert_eq!(req.pread_times, 1);
        assert_eq!(req.pwrite_times, 1);
        assert_eq!(req.copy_on_write_times, 1);
        assert_eq!(req.safe_write_truncate_shorten, 0);

        let data = b"X";
        let mut req = UpdateReq {
            data: data.as_ptr() as _,
            length: data.len() as _,
            offset: 1,
            checksum: crc32c::crc32c(data),
            ..Default::default()
        };
        let chunk = engine.update(chunk_id, &mut req).unwrap();
        assert_eq!(req.allocate_times, 1);
        assert_eq!(req.pread_times, 1);
        assert_eq!(req.pwrite_times, 1);
        let mut actual = [0; 4];
        chunk.pread(&mut actual, 0, false).unwrap();
        assert_eq!(&actual, b"aXcd");

        // A full slot has no tail write, even though write_new_chunk is used.
        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        data.fill(7);
        let mut req = UpdateReq {
            data: data.as_ptr() as _,
            length: data.len() as _,
            checksum: crc32c::crc32c(&data),
            ..Default::default()
        };
        engine.update(b"full_slot", &mut req).unwrap();
        assert_eq!(req.pwrite_times, 1);
    }

    #[test]
    fn test_chunk_metadata_pages_match_full_dump() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();
        let request = |chain_ver| UpdateReq {
            inline_chunk: true,
            data: b"dump".as_ptr() as _,
            length: 4,
            without_checksum: true,
            chain_ver,
            ..Default::default()
        };
        for id in [
            b"p".as_slice(),
            b"p\x80",
            b"p\xff\0",
            b"pa",
            b"pa\0",
            b"qother",
        ] {
            engine.update(id, &mut request(1)).unwrap();
        }
        // Exercise both an updated committed ID and writes with no committed counterpart.
        for id in [b"p\x80".as_slice(), b"p\x80\0", b"p\xff", b"pz", b"pa\xff"] {
            let write = engine.update_chunk(id, &mut request(2)).unwrap();
            engine
                .persist_chunks(&[&write], false, &mut Default::default())
                .unwrap();
        }
        let mut batch = RocksDB::new_write_batch();
        let access = AccessTimestamp::from(u64::MAX);
        engine.meta_store.update_access_timestamp_mut(
            b"pa",
            Default::default(),
            access,
            31,
            &mut batch,
        );
        engine.meta_store.write(batch, false).unwrap();

        let mut expected = engine.query_all_chunks(b"p").unwrap();
        expected.sort_by(|a, b| compare_sync_chunk_ids(&a.0[1..], &b.0[1..]));
        assert_eq!(expected.len(), 9);
        assert_eq!(expected[0].0.as_slice(), b"p");
        assert_eq!(
            expected.iter().filter(|(_, meta)| meta.uncommitted).count(),
            5
        );
        let (_, accessed) = expected
            .iter()
            .find(|(id, _)| id.as_slice() == b"pa")
            .unwrap();
        assert_eq!(
            (accessed.access_timestamp, accessed.access_count),
            (access, 31)
        );
        for (_, meta) in &mut expected {
            assert!(meta.inline_data.take().is_some());
            meta.fragment_checksums = Default::default();
        }

        assert_eq!(
            engine.query_chunk_metadata_page(b"p", b"", 3).unwrap(),
            expected[..3]
        );
        for (index, (id, _)) in expected.iter().enumerate() {
            let page = engine.query_chunk_metadata_page(b"p", id, 3).unwrap();
            assert_eq!(page, expected[index..(index + 3).min(expected.len())]);
        }
        // Seek a missing cursor, as can happen after deletion between pages.
        assert_eq!(
            engine.query_chunk_metadata_page(b"p", b"p\x81", 1).unwrap()[0]
                .0
                .as_slice(),
            b"p\xff"
        );
        assert!(engine
            .query_chunk_metadata_page(b"p", b"pa", 0)
            .unwrap()
            .is_empty());
        for count in [0, 1] {
            assert!(matches!(
                engine.query_chunk_metadata_page(b"wrong prefix", b"", count),
                Err(Error::InvalidArg(_))
            ));
            assert!(matches!(
                engine.query_chunk_metadata_page(b"p", b"qother", count),
                Err(Error::InvalidArg(_))
            ));
        }
        assert!(engine
            .query_chunk_metadata_page(b"x", b"", 1)
            .unwrap()
            .is_empty());
    }

    #[test]
    fn test_chunk_metadata_page_result_limit_counts_distinct_ids() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();
        let request = || UpdateReq {
            inline_chunk: true,
            without_checksum: true,
            data: b"a".as_ptr() as _,
            length: 1,
            ..Default::default()
        };
        let write_pending = |id: &[u8]| {
            let writing = engine.update_chunk(id, &mut request()).unwrap();
            engine
                .persist_chunks(&[&writing], false, &mut Default::default())
                .unwrap();
        };
        for id in [b"p\x80a", b"p\x80b", b"q\x80a"] {
            engine.update(id, &mut request()).unwrap();
        }

        let read = |prefix: &[u8], begin: &[u8], count| {
            engine.query_chunk_metadata_page_with_limit(prefix, begin, count, 2)
        };
        let too_large = |result| {
            assert!(matches!(result, Err(Error::InvalidArg(msg))
            if msg.contains("2 IDs") && msg.contains("pagination")))
        };

        // The pending version of a committed ID occupies only one slot.
        write_pending(b"p\x80a");
        let exact = read(b"p", b"", u32::MAX).unwrap();
        assert_eq!(exact.len(), 2);
        assert!(exact[0].1.uncommitted);
        write_pending(b"p\x80c");
        too_large(read(b"p", b"", u32::MAX));
        let page = read(b"p", b"", 2).unwrap();
        assert_eq!(page, exact);
        assert_eq!(read(b"p", b"p\x80c", 2).unwrap().len(), 1);

        // The first excess committed ID is rejected without decoding its corrupt value.
        let mut batch = RocksDB::new_write_batch();
        batch.put(MetaKey::chunk_meta_key(b"p\x80d", 1), [0xff]);
        engine.meta_store.write(batch, false).unwrap();
        too_large(read(b"p", b"p\x80b", u32::MAX));
        assert!(matches!(
            read(b"p", b"p\x80d", u32::MAX),
            Err(Error::SerializationError(_))
        ));

        // All three records in this namespace are pending. Smaller pages still work.
        for id in [b"w\x80a", b"w\x80b", b"w\x80c"] {
            write_pending(id);
        }
        too_large(read(b"w", b"", u32::MAX));
        assert_eq!(read(b"w", b"", 2).unwrap().len(), 2);
    }

    #[test]
    fn test_sync_chunk_page_commit_during_capture() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();
        let id = b"pchunk";
        let data = b"sync metadata";
        let writing = engine
            .update_chunk(
                id,
                &mut UpdateReq {
                    inline_chunk: true,
                    length: data.len() as _,
                    data: data.as_ptr() as _,
                    without_checksum: true,
                    chain_ver: 7,
                    ..Default::default()
                },
            )
            .unwrap();
        engine
            .persist_chunks(&[&writing], false, &mut Default::default())
            .unwrap();
        let expected = SyncChunkMeta::from(writing.meta());
        assert!(expected.uncommitted);

        let (start_tx, start_rx) = std::sync::mpsc::channel();
        let (published_tx, published_rx) = std::sync::mpsc::channel();
        std::thread::scope(|scope| {
            let engine_ref = &engine;
            let commit = scope.spawn(move || {
                start_rx.recv().unwrap();
                // Use the actual batch-commit stages to stop precisely after
                // RocksDB publication and before writing-list removal.
                let mut chunks = vec![writing];
                let ids = chunks.iter().map(|chunk| chunk.chunk_id.clone()).collect();
                let mut batch = MetaBatch::new();
                let entries = engine_ref
                    .commit_chunks_prepare(&mut chunks, &ids, &mut batch)
                    .unwrap();
                engine_ref.meta_store.write(batch.finish(), false).unwrap();
                published_tx.send(()).unwrap();
                engine_ref.commit_chunks_finish(chunks, entries).unwrap();
            });

            let (captured, mut it) = engine
                .capture_sync_chunk_page(
                    b"p",
                    &SyncChunkBoundary::Start,
                    &SyncChunkBoundary::End,
                    1,
                    || {
                        start_tx.send(()).unwrap();
                        published_rx.recv().unwrap();
                        // Publication is allowed, but removal cannot pass the
                        // guard that protected writing capture and iterator seek.
                        assert!(matches!(
                            engine.writing_list.try_get(b"p".as_slice()),
                            dashmap::try_result::TryResult::Locked
                        ));
                    },
                )
                .unwrap();
            commit.join().unwrap();
            assert!(engine.writing_list.get(b"p".as_slice()).unwrap().is_empty());
            assert!(
                !engine
                    .meta_store
                    .get_chunk_meta(id)
                    .unwrap()
                    .unwrap()
                    .uncommitted
            );

            // The iterator really was established before publication: its old
            // committed view is empty even though live writing is now empty too.
            let committed = engine
                .meta_store
                .query_sync_chunk_page_from_iterator(
                    &mut it,
                    b"p",
                    &SyncChunkBoundary::Start,
                    &SyncChunkBoundary::End,
                    1,
                )
                .unwrap();
            assert!(committed.entries.is_empty());
            let page = engine
                .finish_sync_chunk_page(
                    &mut it,
                    captured,
                    b"p",
                    &SyncChunkBoundary::Start,
                    &SyncChunkBoundary::End,
                    1,
                )
                .unwrap();
            assert_eq!(page.entries, vec![(b"chunk".as_slice().into(), expected)]);
            assert_eq!(page.covered_end, SyncChunkBoundary::End);
            assert!(page.reached_upper_bound);
        });

        // A later call has a fresh view and sees the completed commit.
        let page = engine
            .query_sync_chunk_page(b"p", &SyncChunkBoundary::Start, &SyncChunkBoundary::End, 1)
            .unwrap();
        assert_eq!(page.entries.len(), 1);
        assert!(!page.entries[0].1.uncommitted);
    }

    #[test]
    fn test_engine_normal() {
        let dir = tempfile::tempdir().unwrap();

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();

        let mut config: EngineConfig = toml::from_str(&format!(
            r#"
                path = {:?}
                create = true
                prefix_len = 0
                use_direct_io_for_wal = false
                use_direct_reads = false
                max_background_jobs = 8
                block_cache_size = 0
            "#,
            dir.path()
        ))
        .unwrap();

        {
            let engine = Engine::open(&config).unwrap();
            let _ = format!("{:?}", engine);
            assert!(engine.get(chunk_id).unwrap().is_none());
            assert_eq!(engine.used_size(), UsedSize::default());
            engine
                .count_chunk_sizes()
                .into_iter()
                .for_each(|(_, size)| {
                    assert_eq!(size, UsedSize::default());
                });
            assert!(engine.move_chunk(chunk_id, None).is_ok());

            let allocator = engine.allocators.select_by_size(CHUNK_SIZE_NORMAL).unwrap();
            for _ in 0..1000 {
                let chunk = allocator
                    .allocate(ChunkOwner::from_chunk_id(b"allocator-test"), true)
                    .unwrap();
                assert_eq!(chunk.meta().pos, Position::default());
            }

            let s = CHUNK_SIZE_NORMAL * GroupId::COUNT;
            assert_eq!(engine.used_size().allocated_size, s);
            assert_eq!(engine.used_size().reserved_size, s);

            engine.speed_up_quit();
        }

        {
            let engine = Engine::open(&config).unwrap();
            assert!(engine.get(chunk_id).unwrap().is_none());
            assert_eq!(engine.used_size(), UsedSize::default());
            assert!(engine.write(chunk_id, bytes, 0, 0).is_err());

            let checksum = crc32c::crc32c(bytes);
            let chunk = engine.write(chunk_id, bytes, 0, checksum).unwrap();
            assert_eq!(chunk.meta().pos.chunk_size(), CHUNK_SIZE_SMALL);
            assert_eq!(chunk.meta().pos.group(), 0);
            assert_eq!(chunk.meta().pos.cluster(), 0);
            assert_eq!(chunk.meta().chunk_ver, 1);

            let s = CHUNK_SIZE_SMALL * GroupId::COUNT;
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL);

            let chunk = engine.get(chunk_id).unwrap().unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
            assert_eq!(chunk.meta().len, 12);

            let mut buf = [0u8; 12];
            assert!(chunk.pread(&mut buf, 0, false).is_ok());
            assert_eq!(buf, bytes);
            assert_eq!(chunk.meta().checksum, crc32c::crc32c(&buf));

            let fd_and_offset = chunk.fd_and_offset();
            assert_ne!(fd_and_offset.direct_fd, 0);
            assert_eq!(fd_and_offset.offset, chunk.meta().pos.offset());
        }

        {
            config.create = false;
            let engine = Engine::open(&config).unwrap();

            let mut chunk_map = BTreeMap::new();
            chunk_map.insert(chunk_id, (GetOption::default(), None));
            engine.batch_get(&mut chunk_map, false).unwrap();
            let chunk0 = chunk_map.remove(chunk_id).unwrap().1.unwrap();

            let s = CHUNK_SIZE_SMALL * GroupId::COUNT;
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL);

            let mut buf = [0u8; 12];
            assert!(chunk0.pread(&mut buf, 0, false).is_ok());
            assert_eq!(buf, bytes);
            assert_eq!(chunk0.meta().pos.chunk_size(), CHUNK_SIZE_SMALL);
            assert_eq!(chunk0.meta().pos.group(), 0);
            assert_eq!(chunk0.meta().pos.cluster(), 0);
            assert_eq!(chunk0.meta().checksum, crc32c::crc32c(&buf));

            let chunk1 = engine.move_chunk(chunk_id, None).unwrap().unwrap();
            let mut buf = [0u8; 12];
            assert!(chunk1.pread(&mut buf, 0, false).is_ok());
            assert_eq!(buf, bytes);
            assert_eq!(chunk1.meta().pos.chunk_size(), CHUNK_SIZE_SMALL);
            assert_eq!(chunk1.meta().pos.index(), 1);
            assert_eq!(chunk1.meta().checksum, crc32c::crc32c(&buf));
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL * 2);

            let allocator = engine.allocators.select_by_size(CHUNK_SIZE_SMALL).unwrap();
            assert_eq!(
                allocator
                    .allocate(ChunkOwner::from_chunk_id(b"allocator-test"), true)
                    .unwrap()
                    .meta()
                    .pos,
                Position::new(GroupId::new(CHUNK_SIZE_SMALL, 0, 0), 2)
            );
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL * 2);

            drop(chunk0);
            assert_eq!(
                allocator
                    .allocate(ChunkOwner::from_chunk_id(b"allocator-test"), true)
                    .unwrap()
                    .meta()
                    .pos,
                Position::new(GroupId::new(CHUNK_SIZE_SMALL, 0, 0), 0)
            );
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL);

            drop(chunk1); // still in cache.
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL);

            let chunk2 = engine
                .write(chunk_id, bytes, 12, crc32c::crc32c(bytes))
                .unwrap();
            assert_eq!(chunk2.meta().len, 24);
            assert_eq!(chunk2.meta().pos.index(), 1);
            assert_eq!(chunk2.meta().chunk_ver, 2);
            let mut buf = [0u8; 12];
            chunk2.pread(&mut buf, 12, false).unwrap();
            assert_eq!(buf, bytes);
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL);

            let empty = [0u8; 12];
            let chunk3 = engine
                .write(chunk_id, &empty, 0, crc32c::crc32c(&empty))
                .unwrap();
            assert_eq!(chunk3.meta().len, 24);
            assert_eq!(chunk3.meta().pos.index(), 0);
            assert_eq!(chunk3.meta().chunk_ver, 3);
            let mut buf = [0u8; 12];
            chunk3.pread(&mut buf, 0, false).unwrap();
            assert_eq!(buf, [0u8; 12]);
            chunk3.pread(&mut buf, 12, false).unwrap();
            assert_eq!(buf, bytes);
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL * 2);

            engine.remove(chunk_id).unwrap();
            engine.remove(chunk_id).unwrap();
            assert!(engine.get(chunk_id).unwrap().is_none());
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL * 2);

            let mut buf = [0u8; 12];
            chunk3.pread(&mut buf, 0, false).unwrap();
            assert_eq!(buf, [0u8; 12]);
            chunk3.pread(&mut buf, 12, false).unwrap();
            assert_eq!(buf, bytes);

            drop(chunk3);
            assert_eq!(engine.used_size().reserved_size, s - CHUNK_SIZE_SMALL);

            drop(chunk2);
            assert_eq!(engine.used_size().reserved_size, s);
        }

        {
            let engine = Engine::open(&config).unwrap();
            let s = CHUNK_SIZE_SMALL * GroupId::COUNT;
            assert_eq!(engine.used_size().reserved_size, s);

            engine.start_allocate_workers(2);
            std::thread::sleep(std::time::Duration::from_millis(100));
        }
    }

    #[test]
    fn test_engine_separate_meta_rocksdb_path() {
        let data_dir = tempfile::tempdir().unwrap();
        let meta_dir = tempfile::tempdir().unwrap();
        // Use a nested, not-yet-existing path to verify directories are created.
        let meta_path = meta_dir.path().join("nested").join("meta_db");

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();
        let checksum = crc32c::crc32c(bytes);

        let mut config = EngineConfig {
            path: data_dir.path().into(),
            create: true,
            meta_rocksdb_path: Some(meta_path.clone()),
            ..Default::default()
        };

        {
            let engine = Engine::open(&config).unwrap();
            let chunk = engine.write(chunk_id, bytes, 0, checksum).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
        }

        // The meta RocksDB lives in the standalone dir; no "meta" dir under data path.
        assert!(meta_path.join("CURRENT").exists());
        assert!(!data_dir.path().join("meta").exists());

        // Reopen with create = false; data should still be readable.
        config.create = false;
        let engine = Engine::open(&config).unwrap();
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert_eq!(chunk.meta().len, 12);
        let mut buf = [0u8; 12];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(buf, bytes);

        // The default (None) still uses the legacy `{path}/meta` layout.
        drop(engine);
        let legacy_dir = tempfile::tempdir().unwrap();
        let legacy_config = EngineConfig {
            path: legacy_dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&legacy_config).unwrap();
        drop(engine);
        assert!(legacy_dir.path().join("meta").join("CURRENT").exists());
    }

    #[test]
    fn test_engine_validates_separate_meta_rocksdb_path() {
        let data_dir = tempfile::tempdir().unwrap();
        let meta_dir = tempfile::tempdir().unwrap();
        let existing_meta_path = meta_dir.path().join("existing");
        std::fs::create_dir(&existing_meta_path).unwrap();

        let config = EngineConfig {
            path: data_dir.path().into(),
            create: true,
            meta_rocksdb_path: Some(existing_meta_path.clone()),
            ..Default::default()
        };
        assert_eq!(
            Engine::open(&config).err(),
            Some(Error::InvalidArg(format!(
                "meta rocksdb path {existing_meta_path:?} already exists in create mode"
            )))
        );

        let missing_meta_path = meta_dir.path().join("missing");
        let config = EngineConfig {
            path: data_dir.path().into(),
            create: false,
            meta_rocksdb_path: Some(missing_meta_path.clone()),
            ..Default::default()
        };
        assert_eq!(
            Engine::open(&config).err(),
            Some(Error::InvalidArg(format!(
                "meta rocksdb path {missing_meta_path:?} does not exist in non-create mode"
            )))
        );
    }

    #[test]
    fn test_engine_list_chunks() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks.
        let engine = Engine::open(&config).unwrap();
        let align: usize = ALIGN_SIZE.into();
        const N: usize = 512;
        for i in 1..=N {
            let mut data = create_aligned_vec(Size::from(i * align));
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            let chunk = engine
                .write(&i.to_be_bytes(), &data, (i * align) as u32, checksum)
                .unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
        }

        // 3. list all chunks.
        drop(engine);
        let engine = Engine::open(&config).unwrap();
        let chunks = engine.query_chunks([], [0x80], u64::MAX).unwrap();
        assert_eq!(chunks.len(), N);
        let mut buffer = create_aligned_vec(CHUNK_SIZE_ULTRA);
        for (i, (chunk_id, chunk_meta)) in chunks.iter().enumerate() {
            let i = N - i; // reversed order.
            assert_eq!(&i.to_be_bytes(), &chunk_id[..]);
            let offset = i * align;
            let data_len = i * align;
            let total = Size::from(offset + data_len);
            assert_eq!(chunk_meta.len, total);
            assert_eq!(
                chunk_meta.pos.chunk_size(),
                std::cmp::max(total.next_power_of_two(), CHUNK_SIZE_SMALL)
            );

            let chunk = engine.get(chunk_id).unwrap().unwrap();
            assert_eq!(chunk.meta(), chunk_meta);

            chunk.pread(&mut buffer[..total.into()], 0, false).unwrap();
            assert!(buffer[..offset].iter().all(|v| *v == 0));
            assert!(buffer[offset..total.into()].iter().all(|v| *v == i as u8));
        }

        let mut chunk_map = BTreeMap::new();
        for (chunk_id, _) in &chunks {
            chunk_map.insert(chunk_id.as_slice(), (GetOption::default(), None));
        }
        engine.batch_get(&mut chunk_map, false).unwrap();
        for (_, (_, chunk)) in chunk_map {
            assert!(chunk.is_some());
        }

        let key = vec![1u8; 1 << 20];
        engine.write(&key, &[], 0, 0).unwrap();

        let count = engine.batch_remove([], u64::MAX).unwrap();
        assert_eq!(count, 1 + N as u64);
        for i in 1..=N {
            assert!(engine.get(&i.to_be_bytes()).unwrap().is_none());
        }
        let count = engine.batch_remove([], u64::MAX).unwrap();
        assert_eq!(count, 0);

        let chunks = engine.query_chunks([], [0x80], u64::MAX).unwrap();
        assert!(chunks.is_empty());

        let chunk_id = vec![0u8; 20];
        engine.write(&chunk_id, &[], 0, 0).unwrap();
        let chunks = engine.query_chunks([], [0x80], u64::MAX).unwrap();
        assert_eq!(chunks.len(), 1);

        let chunks = engine.query_chunks([], [0], u64::MAX).unwrap();
        assert!(chunks.is_empty());
    }

    #[test]
    fn test_engine_load() {
        let dir = tempfile::tempdir().unwrap();
        tracing_subscriber::fmt()
            .with_max_level(tracing::Level::INFO)
            .init();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks.
        let engine = Engine::open(&config).unwrap();
        const N: usize = 512;

        let timestamp1 = ChunkMeta::now();
        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..N {
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            let chunk = engine.write(&i.to_le_bytes(), &data, 0, checksum).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
        }
        let timestamp2 = ChunkMeta::now();

        let vec = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(vec.len(), N);

        let vec = engine
            .query_chunks_by_timestamp(&[], timestamp1, timestamp2, None, 10000)
            .unwrap();
        assert_eq!(vec.len(), N);

        for i in 0..N / 2 {
            engine.remove(&i.to_le_bytes()).unwrap();
        }

        let vec = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(vec.len(), N / 2);

        assert_eq!(engine.allocate_groups(0, 0, 8), 1);

        drop(engine);
        let engine = Engine::open(&config).unwrap();
        std::thread::sleep(std::time::Duration::from_millis(100));
        let mut buf = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..N {
            let chunk = engine.get(&i.to_le_bytes()).unwrap();
            if i < N / 2 {
                assert!(chunk.is_none());
            } else {
                let chunk = chunk.unwrap();
                chunk.pread(&mut buf, 0, false).unwrap();
                assert!(buf.iter().all(|&v| v == i as u8));
                assert_eq!(
                    chunk.meta().checksum,
                    crc32c::crc32c(&[i as u8; CHUNK_SIZE_SMALL.0 as _])
                );

                data.fill(!i as u8);
                let checksum = crc32c::crc32c(&data);
                let chunk = engine.write(&i.to_le_bytes(), &data, 0, checksum).unwrap();
                assert_eq!(chunk.meta().chunk_ver, 2);
            }
        }
        let timestamp3 = ChunkMeta::now();
        let vec = engine
            .query_chunks_by_timestamp(&[], timestamp1, timestamp2, None, 10000)
            .unwrap();
        assert_eq!(vec.len(), 0);
        let vec = engine
            .query_chunks_by_timestamp(&[], timestamp2, timestamp3, None, 10000)
            .unwrap();
        assert_eq!(vec.len(), N / 2);

        let mut vec1 = engine
            .query_chunks_by_timestamp(&[], timestamp2, timestamp3, None, 100)
            .unwrap();
        assert_eq!(vec1.len(), 100);
        let (last_chunk_id, last_chunk_meta) = vec1.last().unwrap().clone();
        let vec2 = engine
            .query_chunks_by_timestamp(
                &[],
                last_chunk_meta.timestamp,
                timestamp3,
                Some(&last_chunk_id),
                10000,
            )
            .unwrap();
        assert_eq!(vec2.len(), 156);
        vec1.extend(vec2);
        assert_eq!(vec, vec1);

        drop(engine);
        let engine = Engine::open(&config).unwrap();
        std::thread::sleep(std::time::Duration::from_millis(100));
        for i in 0..N {
            let chunk = engine.get(&i.to_le_bytes()).unwrap();
            if i < N / 2 {
                assert!(chunk.is_none());
            } else {
                let chunk = chunk.unwrap();
                chunk.pread(&mut buf, 0, false).unwrap();
                assert!(buf.iter().all(|&v| v == !i as u8));
                assert_eq!(
                    chunk.meta().checksum,
                    crc32c::crc32c(&[!i as u8; CHUNK_SIZE_SMALL.0 as _])
                );
            }
        }

        let vec = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(vec.len(), N / 2);

        let vec = engine
            .query_chunks_by_timestamp(&[], 0, u64::MAX, None, 10000)
            .unwrap();
        assert_eq!(vec.len(), N / 2);
    }

    #[test]
    fn test_engine_compact() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks.
        let engine = Engine::open(&config).unwrap();

        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..512u32 {
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            let chunk = engine.write(&i.to_le_bytes(), &data, 0, checksum).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
        }

        engine.remove(&255u32.to_le_bytes()).unwrap();
        let chunk1 = engine.allocators.allocate(
            ChunkOwner::from_chunk_id(b"allocator-test"),
            CHUNK_SIZE_SMALL,
            true,
        );
        engine.remove(&511u32.to_le_bytes()).unwrap();
        let chunk2 = engine.allocators.allocate(
            ChunkOwner::from_chunk_id(b"allocator-test"),
            CHUNK_SIZE_SMALL,
            true,
        );

        // 3. remove some chunks.
        for i in 0..512u32 {
            if i % 2 == 0 {
                engine.remove(&i.to_le_bytes()).unwrap();
            }
        }
        assert_eq!(engine.used_size().allocated_size, CHUNK_SIZE_SMALL * 512);
        assert_eq!(engine.used_size().reserved_size, CHUNK_SIZE_SMALL * 256);
        assert_eq!(engine.allocate_groups(0, 0, 16), 0);

        // 4. start a bg read thread.
        let stop = Arc::new(AtomicBool::default());
        let stop_clone = stop.clone();
        let engine_clone = engine.clone();
        let thread = std::thread::spawn(move || {
            let engine = engine_clone;
            let stop = stop_clone;
            while !stop.load(Ordering::Acquire) {
                let mut buf = create_aligned_vec(CHUNK_SIZE_SMALL);
                for i in 0..512u32 {
                    let chunk = engine.get(&i.to_le_bytes()).unwrap();
                    if i % 2 == 0 || i == 255 || i == 511 {
                        assert!(chunk.is_none());
                    } else {
                        let chunk = chunk.unwrap();
                        chunk.pread(&mut buf, 0, false).unwrap();
                        assert!(buf.iter().all(|&v| v == i as u8));
                        assert_eq!(
                            chunk.meta().checksum,
                            crc32c::crc32c(&[i as u8; CHUNK_SIZE_SMALL.0 as _])
                        );
                    }
                }
            }
        });

        // 5. compact.
        assert_eq!(
            engine.compact_groups(CHUNK_SIZE_SMALL.0 * 256, false),
            CompactGroupsResult::default()
        );
        assert_eq!(engine.compact_groups(0, false).compacted_groups, 1);
        assert_eq!(engine.used_size().allocated_size, CHUNK_SIZE_SMALL * 512);
        assert_eq!(engine.used_size().reserved_size, CHUNK_SIZE_SMALL * 256);

        // 6. deallocate previous group.
        drop(chunk1);
        drop(chunk2);
        assert_eq!(engine.compact_groups(0, false).compacted_groups, 1);
        assert_eq!(engine.allocate_groups(0, 0, 16), 1);
        assert_eq!(engine.used_size().allocated_size, CHUNK_SIZE_SMALL * 256);
        assert_eq!(engine.used_size().reserved_size, CHUNK_SIZE_SMALL * 2);
        assert_eq!(
            engine
                .compact_groups(CHUNK_SIZE_SMALL.0 * 2 - 1, false)
                .compacted_groups,
            1
        );

        // 7. stop read chunks.
        stop.store(true, Ordering::SeqCst);
        thread.join().unwrap();
    }

    #[test]
    fn test_engine_truncate() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks.
        let engine = Engine::open(&config).unwrap();
        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..512u32 {
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            let chunk = engine.write(&i.to_le_bytes(), &data, 0, checksum).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
        }

        // 3. extend chunks.
        for i in 0..512u32 {
            let length = i * 131;
            let chunk = engine.write(&i.to_le_bytes(), &[], length, 0).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 2);
            assert_eq!(
                chunk.meta().len,
                std::cmp::max(length, CHUNK_SIZE_SMALL.into())
            );
        }

        // 4. truncate and check.
        let mut buf = create_aligned_vec(CHUNK_SIZE_NORMAL);
        for i in 0..512u32 {
            let length = i * 137;
            let chunk = engine.truncate(&i.to_le_bytes(), length).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 3);
            assert_eq!(chunk.meta().len, length);
            chunk
                .pread(
                    &mut buf[..length.next_multiple_of(ALIGN_SIZE.into()) as usize],
                    0,
                    false,
                )
                .unwrap();

            let bound = std::cmp::min(length, CHUNK_SIZE_SMALL.into()) as usize;
            assert!(buf[..bound].iter().all(|v| *v == i as u8));
            assert!(buf[bound..length as usize].iter().all(|v| *v == 0));
            assert_eq!(
                chunk.meta().checksum,
                crc32c::crc32c(&buf[..length as usize])
            );
        }

        // 4. check version.
        let chunk_id = &511u32.to_le_bytes();
        let mut req = UpdateReq {
            update_ver: 4,
            ..Default::default()
        };
        let chunk = engine.update(chunk_id, &mut req).unwrap();
        assert_eq!(req.out_chain_ver, 0);
        assert_eq!(req.out_commit_ver, 4);
        assert_eq!(req.out_checksum, chunk.meta().checksum);

        engine.update(chunk_id, &mut req).unwrap_err();
        assert_eq!(req.out_chain_ver, 0);
        assert_eq!(req.out_commit_ver, 4);
        assert_eq!(req.out_checksum, chunk.meta().checksum);

        req.update_ver = 6;
        engine.update(chunk_id, &mut req).unwrap_err();
        assert_eq!(req.out_chain_ver, 0);
        assert_eq!(req.out_commit_ver, 4);
        assert_eq!(req.out_checksum, chunk.meta().checksum);

        req.is_syncing = true;
        engine.update(chunk_id, &mut req).unwrap();
        req.is_syncing = false;
        assert_eq!(req.out_chain_ver, 0);
        assert_eq!(req.out_commit_ver, 6);
        assert_eq!(req.out_checksum, 0);
        assert_eq!(req.length, 0);

        req.chain_ver = 1;
        req.update_ver = 7;
        let chunk = engine.update(chunk_id, &mut req).unwrap();
        assert_eq!(req.out_chain_ver, 1);
        assert_eq!(req.out_commit_ver, 7);
        assert_eq!(req.out_checksum, chunk.meta().checksum);

        req.chain_ver = 0;
        req.update_ver = 8;
        engine.update(chunk_id, &mut req).unwrap_err();
        assert_eq!(req.out_chain_ver, 1);
        assert_eq!(req.out_commit_ver, 7);
        assert_eq!(req.out_checksum, chunk.meta().checksum);

        assert_eq!(
            format!("{:?}", chunk.as_ref()),
            format!("{:?}", chunk.meta())
        );
    }

    #[test]
    fn test_engine_extend() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks.
        let engine = Engine::open(&config).unwrap();
        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..512u32 {
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            let chunk = engine.write(&i.to_le_bytes(), &data, 0, checksum).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
        }

        // 3. extend chunks.
        for i in 0..512u32 {
            let mut req = UpdateReq {
                is_truncate: true,
                is_extend: true,
                offset: i * 17,
                ..Default::default()
            };
            let chunk = engine.update(&i.to_le_bytes(), &mut req).unwrap();
            assert_eq!(
                chunk.meta().len,
                std::cmp::max(CHUNK_SIZE_SMALL.0 as u32, i * 17)
            );
        }

        // 4. check content.
        let mut data = create_aligned_vec(CHUNK_SIZE_NORMAL);
        for i in 0..512u32 {
            let chunk = engine.get(&i.to_le_bytes()).unwrap().unwrap();
            let len = chunk.meta().len as usize;
            assert_eq!(
                len,
                std::cmp::max(CHUNK_SIZE_SMALL.0 as usize, (i * 17) as usize)
            );
            chunk.pread(&mut data[..len], 0, false).unwrap();
            assert!(data[..CHUNK_SIZE_SMALL.0 as usize]
                .iter()
                .all(|&c| c == i as u8));
            assert!(data[CHUNK_SIZE_SMALL.0 as usize..len]
                .iter()
                .all(|&c| c == 0));
        }

        // 5. truncate chunks.
        for i in 0..512u32 {
            let mut req = UpdateReq {
                is_truncate: true,
                is_extend: false,
                offset: i * 17,
                ..Default::default()
            };
            let chunk = engine.update(&i.to_le_bytes(), &mut req).unwrap();
            assert_eq!(chunk.meta().len, i * 17);
            let len = chunk.meta().len as usize;
            chunk.pread(&mut data[..len], 0, false).unwrap();
            assert!(
                data[..std::cmp::min(CHUNK_SIZE_SMALL.0 as usize, len as usize)]
                    .iter()
                    .all(|&c| c == i as u8)
            );
        }
    }

    #[test]
    fn test_engine_checksum() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks.
        let engine = Engine::open(&config).unwrap();

        let data = b"etc";
        let checksum = crc32c::crc32c(data);
        engine.write(b"chunk", data, 0, checksum).unwrap();

        let data = b"zzz";
        let checksum = crc32c::crc32c(data);
        let chunk = engine.write(b"chunk", data, 3, checksum).unwrap();

        let mut buf = [0u8; 6];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(crc32c::crc32c(&buf), chunk.meta().checksum);

        // 3. write without checksum
        engine
            .update(
                b"chunk",
                &mut UpdateReq {
                    without_checksum: true,
                    length: data.len() as _,
                    offset: 6,
                    data: data.as_ptr() as u64,
                    expected_tag: unsafe {
                        std::mem::transmute::<&[u8], &[u8]>(chunk.meta().etag.as_slice())
                    },
                    desired_tag: b"desired_tag",
                    ..Default::default()
                },
            )
            .unwrap();

        let err = engine
            .update(
                b"chunk",
                &mut UpdateReq {
                    without_checksum: true,
                    length: data.len() as _,
                    offset: 6,
                    data: data.as_ptr() as u64,
                    expected_tag: b"mismatch",
                    ..Default::default()
                },
            )
            .unwrap_err();
        assert!(matches!(err, Error::ChunkETagMismatch(_)));

        let err = engine
            .update(
                b"chunk",
                &mut UpdateReq {
                    without_checksum: true,
                    length: data.len() as _,
                    offset: 6,
                    data: data.as_ptr() as u64,
                    fail_if_exists: true,
                    ..Default::default()
                },
            )
            .unwrap_err();
        assert!(matches!(err, Error::ChunkAlreadyExists));
    }

    #[test]
    fn test_set_allow_to_allocate() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks.
        let engine = Engine::open(&config).unwrap();
        assert_eq!(engine.allocate_ultra_groups(0, 1, 1), 0);

        engine.set_allow_to_allocate(false);
        assert_eq!(engine.allocate_groups(1, 1, 1), 0);
        assert_eq!(engine.allocate_ultra_groups(0, 1, 1), 0);

        let data = b"etc";
        let checksum = crc32c::crc32c(data);
        let mut req = UpdateReq {
            data: data.as_ptr() as _,
            length: data.len() as _,
            checksum,
            ..Default::default()
        };
        let err = engine.update_chunk(b"chunk", &mut req).unwrap_err();
        assert!(matches!(err, Error::NoSpace));
        assert_eq!(req.meta_lock_times, 1);
        assert_eq!(req.meta_lookup_times, 1);
        assert_eq!(req.allocate_times, 0);
        assert_eq!(req.allocate_latency, 0);
        assert_eq!(req.pread_times, 0);
        assert_eq!(req.pwrite_times, 0);
    }

    #[test]
    fn test_remove_update() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let data = b"etc";
        let checksum = crc32c::crc32c(data);
        {
            let config = EngineConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();

            engine.write(b"chunk", data, 0, checksum).unwrap();
        }

        // 2. remove.
        {
            let config = EngineConfig {
                path: dir.path().into(),
                create: false,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();
            let mut req = UpdateReq {
                is_remove: true,
                is_syncing: true,
                ..Default::default()
            };
            engine.update(b"chunk", &mut req).unwrap();
            assert!(!req.out_non_existent);
            assert_eq!(req.out_checksum, checksum);
            assert_eq!(engine.meta_store.query_used_size(&[]).unwrap(), 0);

            engine.remove(b"chunk").unwrap();
            assert_eq!(engine.meta_store.query_used_size(&[]).unwrap(), 0);
        }
    }

    #[test]
    fn test_engine_writing_list() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunks = engine.query_all_chunks(&[]).unwrap();
        assert!(chunks.is_empty());

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            ..Default::default()
        };
        let chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        assert!(engine
            .writing_list
            .entry(Default::default())
            .or_default()
            .is_empty());
        drop(chunk);

        let mut chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        engine
            .persist_chunks(&[], false, &mut Default::default())
            .unwrap();
        engine
            .persist_chunks(&[&chunk], false, &mut Default::default())
            .unwrap();

        let chunks = engine.query_chunks([], [0x80], u64::MAX).unwrap();
        assert!(chunks.is_empty());

        let chunks = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(chunks.len(), 1);
        assert_eq!(&chunks[0].1, chunk.meta());

        chunk.chunk.set_chain_ver(3);
        let mut meta = chunk.meta().clone();
        engine
            .commit_chunks(vec![chunk], false, &mut Default::default())
            .unwrap();
        assert!(engine
            .writing_list
            .entry(Default::default())
            .or_default()
            .is_empty());

        let chunks = engine.query_chunks([], [0x80], u64::MAX).unwrap();
        assert_eq!(chunks.len(), 1);
        meta.uncommitted = false;
        assert_eq!(chunks[0].1, meta);

        let mut writing_chunks = vec![];
        let remove = engine
            .update_chunk(
                b"remove",
                &mut UpdateReq {
                    is_remove: true,
                    ..Default::default()
                },
            )
            .unwrap();
        writing_chunks.push(remove);

        let new_chunk = engine
            .update_chunk(
                b"new_chunk",
                &mut UpdateReq {
                    length: bytes.len() as _,
                    data: bytes.as_ptr() as _,
                    without_checksum: true,
                    ..Default::default()
                },
            )
            .unwrap();
        writing_chunks.push(new_chunk);

        let update = engine
            .update_chunk(
                chunk_id,
                &mut UpdateReq {
                    offset: bytes.len() as _,
                    length: bytes.len() as _,
                    data: bytes.as_ptr() as _,
                    without_checksum: true,
                    chain_ver: 3,
                    ..Default::default()
                },
            )
            .unwrap();
        writing_chunks.push(update);
        let refs = writing_chunks.iter().collect::<Vec<_>>();
        engine
            .persist_chunks(&refs, false, &mut Default::default())
            .unwrap();

        assert_eq!(
            engine
                .writing_list
                .entry(Default::default())
                .or_default()
                .len(),
            3
        );

        assert_eq!(engine.query_chunks([], [0x80], u64::MAX).unwrap().len(), 1);
        let chunks = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(chunks.len(), 3);
        for (id, meta) in chunks {
            if id == chunk_id {
                assert_eq!(meta.len as usize, bytes.len() * 2);
            } else if id.as_slice() == b"new_chunk" {
                assert_eq!(meta.len as usize, bytes.len());
            } else {
                assert_eq!(id.as_slice(), b"remove");
            }
        }

        engine
            .commit_chunks(Default::default(), false, &mut Default::default())
            .unwrap();
        engine
            .persist_and_commit_chunks(&[], writing_chunks, false, &mut Default::default())
            .unwrap();
        assert!(engine
            .writing_list
            .entry(Default::default())
            .or_default()
            .is_empty());
    }

    #[test]
    fn test_engine_persist_writing_list() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            ..Default::default()
        };
        let chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        assert!(engine
            .writing_list
            .entry(Default::default())
            .or_default()
            .is_empty());
        engine
            .persist_chunks(&[&chunk], false, &mut Default::default())
            .unwrap();
        assert!(!engine
            .writing_list
            .entry(Default::default())
            .or_default()
            .is_empty());

        let mut chunks = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(chunks.len(), 1);
        assert_eq!(&chunks[0].1, chunk.meta());
        assert!(chunk.meta().uncommitted);

        let uncommitted_chunks = engine.query_uncommitted_chunks(&[]).unwrap();
        assert_eq!(uncommitted_chunks.len(), 1);
        assert_eq!(chunks, uncommitted_chunks);

        drop(chunk);
        drop(engine);

        let engine = Engine::open(&config).unwrap();
        let uncommitted_chunks = engine.query_uncommitted_chunks(&[]).unwrap();
        assert_eq!(uncommitted_chunks.len(), 1);
        assert_eq!(chunks, uncommitted_chunks);

        assert!(engine.get(chunk_id).unwrap().is_none());
        let chain_ver = 233;
        let uncommitted_chunks = engine.handle_uncommitted_chunks(&[], chain_ver).unwrap();
        assert_eq!(uncommitted_chunks.len(), 1);
        for chunk in &mut chunks {
            chunk.1.chain_ver = chain_ver;
        }
        assert_eq!(chunks, uncommitted_chunks);

        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert!(!chunk.meta().uncommitted);
        assert_eq!(chunk.meta().chain_ver, chain_ver);
    }

    #[test]
    fn test_engine_persist_writing_list_2() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            ..Default::default()
        };
        let _ = engine.update(chunk_id, &mut req).unwrap();
        assert!(engine
            .writing_list
            .entry(Default::default())
            .or_default()
            .is_empty());

        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            offset: bytes.len() as _,
            without_checksum: true,
            ..Default::default()
        };
        let chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        engine
            .persist_chunks(&[&chunk], false, &mut Default::default())
            .unwrap();
        assert!(!engine
            .writing_list
            .entry(Default::default())
            .or_default()
            .is_empty());

        let mut chunk_map = BTreeMap::new();
        engine.batch_get(&mut chunk_map, false).unwrap();
        chunk_map.insert(chunk_id, (GetOption::default(), None));
        engine.batch_get(&mut chunk_map, false).unwrap();
        assert!(
            !chunk_map
                .get(chunk_id)
                .unwrap()
                .1
                .as_ref()
                .unwrap()
                .meta()
                .uncommitted
        );
        chunk_map.insert(chunk_id, (GetOption::default(), None));
        engine.batch_get(&mut chunk_map, true).unwrap();
        assert!(
            chunk_map
                .get(chunk_id)
                .unwrap()
                .1
                .as_ref()
                .unwrap()
                .meta()
                .uncommitted
        );

        let chunks = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(chunks.len(), 1);
        assert_eq!(&chunks[0].1, chunk.meta());
        assert!(chunk.meta().uncommitted);

        let uncommitted_chunks = engine.query_uncommitted_chunks(&[]).unwrap();
        assert_eq!(uncommitted_chunks.len(), 1);
        assert_eq!(chunks, uncommitted_chunks);

        drop(chunk);

        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            offset: bytes.len() as _,
            without_checksum: true,
            ..Default::default()
        };
        let chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        engine
            .persist_and_commit_chunks(&[&chunk], vec![], false, &mut Default::default())
            .unwrap();
        drop(chunk);

        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            offset: bytes.len() as _,
            without_checksum: true,
            ..Default::default()
        };
        let chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        engine
            .persist_and_commit_chunks(&[&chunk], vec![], false, &mut Default::default())
            .unwrap();
        drop(chunk);

        drop(engine);

        let engine = Engine::open(&config).unwrap();
        let chunks = engine.query_uncommitted_chunks(&[]).unwrap();
        assert_eq!(chunks.len(), 1);

        engine.handle_uncommitted_chunks(&[], 2).unwrap();
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert_eq!(chunk.meta().len as usize, bytes.len() * 2);
    }

    fn test_engine_persist_writing_list_remove(inline_chunk: bool) {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap();

        let mut req = UpdateReq {
            is_remove: true,
            ..Default::default()
        };
        let chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        engine
            .persist_chunks(&[&chunk], false, &mut Default::default())
            .unwrap();

        let mut chunks = engine.query_all_chunks(&[]).unwrap();
        assert_eq!(chunks.len(), 1);
        assert_eq!(&chunks[0].1, chunk.meta());
        assert!(chunk.meta().uncommitted);

        let uncommitted_chunks = engine.query_uncommitted_chunks(&[]).unwrap();
        assert_eq!(uncommitted_chunks.len(), 1);
        assert_eq!(chunks, uncommitted_chunks);

        drop(chunk);
        drop(engine);

        let engine = Engine::open(&config).unwrap();
        let uncommitted_chunks = engine.query_uncommitted_chunks(&[]).unwrap();
        assert_eq!(uncommitted_chunks.len(), 1);
        assert_eq!(chunks, uncommitted_chunks);

        assert!(engine.get(chunk_id).unwrap().is_some());
        let chain_ver = 233;
        let uncommitted_chunks = engine.handle_uncommitted_chunks(&[], chain_ver).unwrap();
        assert_eq!(uncommitted_chunks.len(), 1);
        for chunk in &mut chunks {
            chunk.1.chain_ver = chain_ver;
        }
        assert_eq!(chunks, uncommitted_chunks);

        let chunk = engine.get(chunk_id).unwrap();
        assert!(chunk.is_none());
    }

    #[test]
    fn test_writing_chunk_not_in_list_3() {
        test_engine_persist_writing_list_remove(false);
    }

    #[test]
    fn test_writing_chunk_not_in_list_4() {
        test_engine_persist_writing_list_remove(true);
    }

    #[test]
    fn test_engine_concurrent_update_and_get() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();
        let checksum = crc32c::crc32c(bytes);

        let start = std::time::Instant::now();
        let duration = std::time::Duration::from_secs(2);
        let engine_clone = engine.clone();
        let commit_thread = std::thread::spawn(move || {
            while std::time::Instant::now().duration_since(start) < duration {
                engine.write(chunk_id, bytes, 0, checksum).unwrap();
                engine.remove(chunk_id).unwrap();
            }
        });

        let get_thread = std::thread::spawn(move || {
            while std::time::Instant::now().duration_since(start) < duration {
                let _ = engine_clone.get(chunk_id).unwrap();
            }
        });

        get_thread.join().unwrap();
        commit_thread.join().unwrap();
    }

    #[test]
    fn test_engine_inline_chunk() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = "chunk01".as_bytes();
        let bytes = "hello world!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            ..Default::default()
        };
        let _ = engine.update(chunk_id, &mut req).unwrap();

        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert!(chunk.is_inline());
        assert_eq!(chunk.meta().len, bytes.len() as u32);
        assert_eq!(chunk.meta().inline_data.as_ref().unwrap(), bytes);
        drop(chunk);

        let bytes = "hi!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            ..Default::default()
        };
        let chunk = engine.update(chunk_id, &mut req).unwrap();
        assert!(chunk.is_inline());
        assert_eq!(chunk.meta().len, bytes.len() as u32);
        assert_eq!(chunk.meta().inline_data.as_ref().unwrap(), bytes);
        drop(chunk);

        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            offset: 1,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap_err();

        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            is_truncate: true,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap_err();

        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: false,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap_err();

        // The inline limit is inclusive: exactly CHUNK_SIZE_INLINE bytes fit.
        let bytes = vec![1u8; CHUNK_SIZE_INLINE.0 as usize];
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            ..Default::default()
        };
        let chunk = engine.update(chunk_id, &mut req).unwrap();
        assert!(chunk.is_inline());
        assert_eq!(chunk.meta().len, bytes.len() as u32);
        assert_eq!(chunk.meta().inline_data.as_ref().unwrap(), bytes.as_slice());
        drop(chunk);

        // One byte beyond the inline limit is rejected.
        let bytes = vec![1u8; CHUNK_SIZE_INLINE.0 as usize + 1];
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap_err();

        let mut req = UpdateReq {
            length: 0,
            data: 0,
            without_checksum: true,
            inline_chunk: true,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap_err();

        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            is_syncing: true,
            ..Default::default()
        };
        let chunk = engine.update(chunk_id, &mut req).unwrap();
        assert!(!chunk.is_inline());
        let mut buf = vec![0u8; bytes.len()];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(bytes.as_slice(), buf.as_slice());
        drop(chunk);

        let bytes = "hi!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            is_syncing: true,
            ..Default::default()
        };
        let chunk = engine.update(chunk_id, &mut req).unwrap();
        assert!(chunk.is_inline());
        assert_eq!(chunk.meta().len, bytes.len() as u32);
        assert_eq!(chunk.meta().inline_data.as_ref().unwrap(), bytes);
        drop(chunk);

        let bytes = "hi!".as_bytes();
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            without_checksum: true,
            inline_chunk: true,
            is_syncing: true,
            offset: 1,
            ..Default::default()
        };
        engine.update(chunk_id, &mut req).unwrap_err();

        let bytes = "hi!".as_bytes();
        let checksum = 12345u32;
        let mut req = UpdateReq {
            length: bytes.len() as _,
            data: bytes.as_ptr() as _,
            checksum,
            inline_chunk: true,
            is_syncing: true,
            ..Default::default()
        };
        let err = engine.update(chunk_id, &mut req).unwrap_err();
        assert!(matches!(err, Error::ChecksumMismatch(_)));

        drop(engine);

        let engine = Engine::open(&config).unwrap();
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert!(chunk.is_inline());
        assert_eq!(chunk.meta().len, 3);
        assert_eq!(chunk.meta().inline_data.as_ref().unwrap(), b"hi!");
        engine.move_chunk(chunk_id, None).unwrap();
        engine.remove(chunk_id).unwrap();
    }

    #[test]
    fn test_append_growth_adds_extents() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write a small chunk.
        let engine = Engine::open(&config).unwrap();
        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        data.fill(1);
        let checksum = crc32c::crc32c(&data);
        let chunk = engine.write(b"hello", &data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), CHUNK_SIZE_SMALL);
        drop(chunk);

        let chunk = engine
            .update_chunk(
                b"hello",
                &mut UpdateReq {
                    length: data.len() as _,
                    offset: data.len() as _,
                    data: data.as_ptr() as u64,
                    checksum,
                    ..Default::default()
                },
            )
            .unwrap();
        let chunk = engine.commit_chunk(chunk, false).unwrap();
        assert_eq!(chunk.capacity(), CHUNK_SIZE_SMALL.0 as u32 * 2);
        assert_eq!(chunk.meta().positions().count(), 2);

        let chunk = engine
            .update_chunk(
                b"hello",
                &mut UpdateReq {
                    length: data.len() as _,
                    offset: CHUNK_SIZE_SMALL.0 as u32 * 4,
                    data: data.as_ptr() as u64,
                    checksum,
                    ..Default::default()
                },
            )
            .unwrap();
        let chunk = engine.commit_chunk(chunk, false).unwrap();
        assert_eq!(chunk.capacity(), CHUNK_SIZE_NORMAL.0 as u32);
        assert_eq!(chunk.meta().positions().count(), 4);
    }

    #[test]
    fn test_batch_query_chunks() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write chunks with different prefixes.
        let engine = Engine::open(&config).unwrap();

        let align: usize = ALIGN_SIZE.into();

        // Write chunks in range [a000, a999]
        for i in 0..10 {
            let chunk_id = format!("a{:03}", i);
            let mut data = create_aligned_vec(ALIGN_SIZE);
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            engine
                .write(chunk_id.as_bytes(), &data, 0, checksum)
                .unwrap();
        }

        // Write chunks in range [b000, b999]
        for i in 0..8 {
            let chunk_id = format!("b{:03}", i);
            let mut data = create_aligned_vec(ALIGN_SIZE * 2);
            data.fill((i + 10) as u8);
            let checksum = crc32c::crc32c(&data);
            engine
                .write(chunk_id.as_bytes(), &data, 0, checksum)
                .unwrap();
        }

        // Write chunks in range [c000, c999]
        for i in 0..5 {
            let chunk_id = format!("c{:03}", i);
            let mut data = create_aligned_vec(ALIGN_SIZE);
            data.fill((i + 20) as u8);
            let checksum = crc32c::crc32c(&data);
            engine
                .write(chunk_id.as_bytes(), &data, 0, checksum)
                .unwrap();
        }

        // 3. test single range query
        let ranges = vec![(b"a".as_slice(), b"b".as_slice(), 100u64)];
        let results = engine.batch_query_chunks(ranges).unwrap();
        assert_eq!(results.len(), 1);
        assert_eq!(results[0].len(), 10);

        // Verify the chunks are correct
        for (idx, (chunk_id, chunk_meta)) in results[0].iter().enumerate() {
            let expected_id = format!("a{:03}", 9 - idx); // reversed order
            assert_eq!(chunk_id.as_slice(), expected_id.as_bytes());
            assert_eq!(chunk_meta.len, align as u32);
        }

        // 4. test multiple range query
        let ranges = vec![
            (b"a".as_slice(), b"b".as_slice(), 5u64),
            (b"b".as_slice(), b"c".as_slice(), 3u64),
            (b"c".as_slice(), b"d".as_slice(), 10u64),
        ];
        let results = engine.batch_query_chunks(ranges).unwrap();
        assert_eq!(results.len(), 3);
        assert_eq!(results[0].len(), 5); // first 5 from 'a' range
        assert_eq!(results[1].len(), 3); // first 3 from 'b' range
        assert_eq!(results[2].len(), 5); // all 5 from 'c' range

        // Verify chunk IDs
        for (chunk_id, _) in &results[0] {
            assert!(chunk_id.starts_with(b"a"));
        }
        for (chunk_id, _) in &results[1] {
            assert!(chunk_id.starts_with(b"b"));
        }
        for (chunk_id, _) in &results[2] {
            assert!(chunk_id.starts_with(b"c"));
        }

        // 5. test empty ranges
        let empty_ranges = vec![];
        let results = engine.batch_query_chunks(empty_ranges).unwrap();
        assert_eq!(results.len(), 0);

        // 6. test ranges with no matching chunks
        let ranges = vec![
            (b"x".as_slice(), b"y".as_slice(), 10u64),
            (b"z".as_slice(), b"zz".as_slice(), 10u64),
        ];
        let results = engine.batch_query_chunks(ranges).unwrap();
        assert_eq!(results.len(), 2);
        assert_eq!(results[0].len(), 0);
        assert_eq!(results[1].len(), 0);

        // 7. test mixed ranges (some with results, some without)
        let ranges = vec![
            (b"a".as_slice(), b"b".as_slice(), 2u64),
            (b"x".as_slice(), b"y".as_slice(), 10u64),
            (b"c".as_slice(), b"d".as_slice(), 3u64),
        ];
        let results = engine.batch_query_chunks(ranges).unwrap();
        assert_eq!(results.len(), 3);
        assert_eq!(results[0].len(), 2); // 2 from 'a' range
        assert_eq!(results[1].len(), 0); // none from 'x' range
        assert_eq!(results[2].len(), 3); // 3 from 'c' range
    }

    #[test]
    fn test_batch_query_chunks_consistency() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        let engine = Engine::open(&config).unwrap();

        // Write initial chunks
        for i in 0..20 {
            let chunk_id = format!("test{:03}", i);
            let mut data = create_aligned_vec(Size::from(1024));
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            engine
                .write(chunk_id.as_bytes(), &data, 0, checksum)
                .unwrap();
        }

        // Test that batch query results match individual queries
        let ranges = vec![
            (b"test000".as_slice(), b"test010".as_slice(), 100u64),
            (b"test010".as_slice(), b"test020".as_slice(), 100u64),
        ];

        let batch_results = engine.batch_query_chunks(ranges).unwrap();

        let individual_result1 = engine.query_chunks(b"test000", b"test010", 100).unwrap();
        let individual_result2 = engine.query_chunks(b"test010", b"test020", 100).unwrap();

        assert_eq!(batch_results[0], individual_result1);
        assert_eq!(batch_results[1], individual_result2);
    }

    #[test]
    fn test_batch_query_chunks_with_max_count_limits() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        let engine = Engine::open(&config).unwrap();

        // Write 50 chunks with the same prefix
        for i in 0..50 {
            let chunk_id = format!("prefix{:03}", i);
            let mut data = create_aligned_vec(Size::from(1024));
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            engine
                .write(chunk_id.as_bytes(), &data, 0, checksum)
                .unwrap();
        }

        // Test max_count limits
        let ranges = vec![
            (b"prefix".as_slice(), b"prefiy".as_slice(), 0u64), // no seek or results
            (b"prefix".as_slice(), b"prefiy".as_slice(), 1u64), // smallest list
            (b"prefix".as_slice(), b"prefiy".as_slice(), 10u64), // should limit to 10
            (b"prefix".as_slice(), b"prefiy".as_slice(), 25u64), // should limit to 25
            (b"prefix".as_slice(), b"prefiy".as_slice(), 100u64), // should get all 50
            (b"prefix".as_slice(), b"prefiy".as_slice(), u64::MAX), // unlimited
        ];

        let results = engine.batch_query_chunks(ranges).unwrap();
        assert_eq!(results.len(), 6);
        assert!(results[0].is_empty());
        assert_eq!(results[1].len(), 1);
        assert_eq!(results[2].len(), 10);
        assert_eq!(results[3].len(), 25);
        assert_eq!(results[4].len(), 50);
        assert_eq!(results[5], results[4]);
        for chunks in &results[1..4] {
            assert_eq!(chunks, &results[5][..chunks.len()]);
        }
    }

    #[test]
    fn test_commit_chunks() {
        let dir = tempfile::tempdir().unwrap();

        // 1. prepare.
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 2. write a small chunk.
        let engine = Engine::open(&config).unwrap();

        for i in 0..2 {
            let chunk1 = engine
                .update_chunk(
                    b"hello",
                    &mut UpdateReq {
                        without_checksum: true,
                        data: b"world".as_ptr() as _,
                        length: 5,
                        ..Default::default()
                    },
                )
                .unwrap();
            let chunk2 = engine
                .update_chunk(
                    b"hello",
                    &mut UpdateReq {
                        without_checksum: true,
                        data: b"world".as_ptr() as _,
                        length: 5,
                        ..Default::default()
                    },
                )
                .unwrap();

            if i == 0 {
                engine
                    .commit_chunks(vec![chunk1, chunk2], false, &mut Default::default())
                    .unwrap_err();
            } else {
                engine
                    .persist_and_commit_chunks(
                        &[],
                        vec![chunk1, chunk2],
                        false,
                        &mut Default::default(),
                    )
                    .unwrap_err();
            }
        }
    }

    #[test]
    fn test_fragment_checksums() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Test 1: Write data smaller than one fragment (64 KiB)
        let small_data = vec![1u8; 1024];
        let checksum = crc32c::crc32c(&small_data);
        let chunk = engine.write(b"small", &small_data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().fragment_checksums.len(), 1);
        assert_eq!(
            chunk.meta().fragment_checksums[0],
            crc32c::crc32c(&small_data)
        );

        // Test 2: Write exactly one fragment (64 KiB)
        let one_fragment = vec![2u8; FRAGMENT_SIZE];
        let checksum = crc32c::crc32c(&one_fragment);
        let chunk = engine
            .write(b"one_frag", &one_fragment, 0, checksum)
            .unwrap();
        assert_eq!(chunk.meta().fragment_checksums.len(), 1);
        assert_eq!(
            chunk.meta().fragment_checksums[0],
            crc32c::crc32c(&one_fragment)
        );

        // Test 3: Write two fragments (128 KiB)
        let two_fragments = vec![3u8; 2 * FRAGMENT_SIZE];
        let checksum = crc32c::crc32c(&two_fragments);
        let chunk = engine
            .write(b"two_frag", &two_fragments, 0, checksum)
            .unwrap();
        assert_eq!(chunk.meta().fragment_checksums.len(), 2);
        assert_eq!(
            chunk.meta().fragment_checksums[0],
            crc32c::crc32c(&two_fragments[..FRAGMENT_SIZE])
        );
        assert_eq!(
            chunk.meta().fragment_checksums[1],
            crc32c::crc32c(&two_fragments[FRAGMENT_SIZE..])
        );

        // Test 4: Write partial second fragment (64 KiB + 1024 bytes)
        let partial = vec![4u8; FRAGMENT_SIZE + 1024];
        let checksum = crc32c::crc32c(&partial);
        let chunk = engine.write(b"partial", &partial, 0, checksum).unwrap();
        assert_eq!(chunk.meta().fragment_checksums.len(), 2);
        assert_eq!(
            chunk.meta().fragment_checksums[0],
            crc32c::crc32c(&partial[..FRAGMENT_SIZE])
        );
        assert_eq!(
            chunk.meta().fragment_checksums[1],
            crc32c::crc32c(&partial[FRAGMENT_SIZE..])
        );

        // Test 5: Append data and verify fragment checksums are updated
        let append_data = vec![5u8; 1024];
        let append_checksum = crc32c::crc32c(&append_data);
        let chunk = engine
            .write(
                b"small",
                &append_data,
                small_data.len() as u32,
                append_checksum,
            )
            .unwrap();
        // Total is now 2048 bytes, still one fragment
        assert_eq!(chunk.meta().fragment_checksums.len(), 1);
        // The fragment checksum should be for the combined data
        let mut combined = small_data.clone();
        combined.extend(&append_data);
        assert_eq!(
            chunk.meta().fragment_checksums[0],
            crc32c::crc32c(&combined)
        );

        // Test 6: Truncate and verify fragment checksums are updated
        let chunk = engine.truncate(b"two_frag", FRAGMENT_SIZE as u32).unwrap();
        assert_eq!(chunk.meta().fragment_checksums.len(), 1);
        assert_eq!(
            chunk.meta().fragment_checksums[0],
            crc32c::crc32c(&two_fragments[..FRAGMENT_SIZE])
        );

        // Test 7: Inline chunks should have empty fragment checksums
        let inline_data = b"inline data".to_vec();
        let inline_checksum = crc32c::crc32c(&inline_data);
        let mut req = UpdateReq {
            length: inline_data.len() as _,
            data: inline_data.as_ptr() as _,
            checksum: inline_checksum,
            inline_chunk: true,
            ..Default::default()
        };
        let chunk = engine.update(b"inline", &mut req).unwrap();
        assert!(chunk.is_inline());
        assert!(chunk.meta().fragment_checksums.is_empty());

        // Test 8: Append data that crosses a fragment boundary.
        let append_data = vec![8u8; FRAGMENT_SIZE];
        let append_checksum = crc32c::crc32c(&append_data);
        let chunk = engine
            .write(
                b"partial",
                &append_data,
                partial.len() as u32 + 1,
                append_checksum,
            )
            .unwrap();
        assert_eq!(chunk.meta().fragment_checksums.len(), 3);
        let mut combined = partial.clone();
        combined.push(0u8);
        combined.extend(&append_data);
        assert_eq!(chunk.meta().checksum, crc32c::crc32c(&combined));
        assert_eq!(chunk.meta().len, combined.len() as u32);
        for (fragment, &crc32c) in combined
            .chunks(FRAGMENT_SIZE)
            .zip(&chunk.meta().fragment_checksums)
        {
            assert_eq!(crc32c::crc32c(fragment), crc32c);
        }

        // Test 9: Append data with hole.
        let chunk = engine
            .write(
                b"partial",
                &append_data,
                FRAGMENT_SIZE as u32 * 4 + 1024,
                append_checksum,
            )
            .unwrap();
        assert_eq!(chunk.meta().fragment_checksums.len(), 6);
        combined.extend(&vec![0u8; FRAGMENT_SIZE * 2 - 1]);
        combined.extend(&append_data);
        assert_eq!(chunk.meta().checksum, crc32c::crc32c(&combined));
        for (fragment, &crc32c) in combined
            .chunks(FRAGMENT_SIZE)
            .zip(&chunk.meta().fragment_checksums)
        {
            assert_eq!(crc32c::crc32c(fragment), crc32c);
        }
    }

    #[test]
    fn test_prefix_len() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 3,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let data = "hello".as_bytes();
        let checksum = crc32c::crc32c(data);
        engine.write(b"ab", data, 0, checksum).unwrap_err();
        engine.write(b"abc", data, 0, checksum).unwrap();
    }

    #[test]
    fn test_checksum_mismatch() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // aligned safe write.
        let mut data = AlignedBuffer::new(CHUNK_SIZE_SMALL.into());
        data.fill(1);
        let checksum = crc32c::crc32c(&data);
        let err = engine
            .write(b"chunk01", &data, 0, checksum ^ 1)
            .unwrap_err();
        assert!(matches!(err, Error::ChecksumMismatch(_)));
        engine.write(b"chunk01", &data, 0, checksum).unwrap();

        // unaligned safe write.
        let data = b"hello";
        let checksum = crc32c::crc32c(data);
        let err = engine
            .write(b"chunk01", data, CHUNK_SIZE_SMALL.into(), checksum ^ 1)
            .unwrap_err();
        assert!(matches!(err, Error::ChecksumMismatch(_)));
        engine
            .write(b"chunk01", data, CHUNK_SIZE_SMALL.into(), checksum)
            .unwrap();

        // cow skip read.
        let err = engine.write(b"chunk01", data, 0, checksum ^ 1).unwrap_err();
        assert!(matches!(err, Error::ChecksumMismatch(_)));
        engine.write(b"chunk01", data, 0, checksum).unwrap();

        // cow not skip read.
        let data = vec![0u8; CHUNK_SIZE_SMALL.0 as usize + 10];
        let checksum = crc32c::crc32c(&data);
        let err = engine
            .write(b"chunk01", &data, 0, checksum ^ 1)
            .unwrap_err();
        assert!(matches!(err, Error::ChecksumMismatch(_)));
        engine.write(b"chunk01", &data, 0, checksum).unwrap();
    }

    #[test]
    fn test_update_checksum_mismatch_sources() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"checksum_source";
        let original = vec![0xA5u8; (ALIGN_SIZE.0 * 2) as usize];
        let original_checksum = crc32c::crc32c(&original);
        let chunk = engine
            .write(chunk_id, &original, 0, original_checksum)
            .unwrap();

        // A bad checksum on a correct partial-write payload is classified as
        // incoming before copy_on_write reads the old chunk.
        let patch = b"new payload";
        let patch_checksum = crc32c::crc32c(patch);
        let mut incoming_req = UpdateReq {
            length: patch.len() as _,
            offset: 1,
            data: patch.as_ptr() as _,
            checksum: patch_checksum ^ 1,
            ..Default::default()
        };
        let err = engine
            .update_chunk(chunk_id, &mut incoming_req)
            .err()
            .unwrap();
        assert!(matches!(err, Error::ChecksumMismatch(_)));
        assert_eq!(
            incoming_req.out_checksum_mismatch_source,
            ChecksumMismatchSource::IncomingWrite as u8
        );
        assert_eq!(
            incoming_req.out_checksum_mismatch_expected,
            patch_checksum ^ 1
        );
        assert_eq!(incoming_req.out_checksum_mismatch_actual, patch_checksum);
        assert_eq!(incoming_req.allocate_times, 1);
        assert_eq!(incoming_req.pread_times, 0);
        assert_eq!(incoming_req.pwrite_times, 0);

        // Corrupt the old chunk on disk, then submit a valid partial payload.
        // copy_on_write must attribute the mismatch to the stored data read.
        let corrupt = b"corrupted!!";
        chunk.pwrite(corrupt, 0, false).unwrap();
        let mut corrupted = original.clone();
        corrupted[..corrupt.len()].copy_from_slice(corrupt);
        let corrupted_checksum = crc32c::crc32c(&corrupted);

        let mut stored_req = UpdateReq {
            length: patch.len() as _,
            offset: 1,
            data: patch.as_ptr() as _,
            checksum: patch_checksum,
            ..Default::default()
        };
        let err = engine
            .update_chunk(chunk_id, &mut stored_req)
            .err()
            .unwrap();
        assert!(matches!(err, Error::ChecksumMismatch(_)));
        assert_eq!(
            stored_req.out_checksum_mismatch_source,
            ChecksumMismatchSource::StoredDataRead as u8
        );
        assert_eq!(stored_req.out_checksum_mismatch_expected, original_checksum);
        assert_eq!(stored_req.out_checksum_mismatch_actual, corrupted_checksum);
        assert_eq!(stored_req.allocate_times, 1);
        assert_eq!(stored_req.pread_times, 1);
        assert_eq!(stored_req.pwrite_times, 0);
    }

    #[test]
    fn test_update_stored_data_read_io_error_source() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"read_io_source";
        let original = vec![0xA5u8; (ALIGN_SIZE.0 * 2) as usize];
        let chunk = engine
            .write(chunk_id, &original, 0, crc32c::crc32c(&original))
            .unwrap();
        let fd_and_offset = chunk.fd_and_offset();
        let truncate_result = unsafe {
            libc::ftruncate(fd_and_offset.normal_fd, fd_and_offset.offset as libc::off_t)
        };
        assert_eq!(truncate_result, 0);

        let patch = b"valid payload";
        let mut req = UpdateReq {
            length: patch.len() as _,
            offset: 1,
            data: patch.as_ptr() as _,
            checksum: crc32c::crc32c(patch),
            ..Default::default()
        };
        let err = engine.update_chunk(chunk_id, &mut req).err().unwrap();
        assert!(matches!(err, Error::IoError(_)));
        assert_eq!(
            req.out_io_error_source,
            UpdateIoErrorSource::StoredDataRead as u8
        );
        assert_eq!(req.allocate_times, 1);
        assert_eq!(req.pread_times, 0);
        assert_eq!(req.pread_latency, 0);
        assert_eq!(req.pwrite_times, 0);
        assert_eq!(req.copy_on_write_read_times, 0);
    }

    #[test]
    fn test_dirty_chunk_sync_flow() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            use_direct_io_for_wal: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Initially no dirty chunks.
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);

        // Manually add some dirty chunk entries via meta_store for testing.
        let mut write_batch = RocksDB::new_write_batch();
        engine
            .meta_store
            .add_dirty_chunk_mut(b"chunk1", &mut write_batch);
        engine
            .meta_store
            .add_dirty_chunk_mut(b"chunk2", &mut write_batch);
        engine
            .meta_store
            .add_dirty_chunk_mut(b"chunk3", &mut write_batch);
        engine.meta_store.write(write_batch, true).unwrap();

        // Now we have 3 dirty chunks.
        assert_eq!(engine.count_dirty_chunks().unwrap(), 3);

        // Sync and clear dirty chunks.
        let count = engine.sync_and_clear_dirty_chunks().unwrap();
        assert_eq!(count, 3);

        // No more dirty chunks.
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);

        // Call again should return 0.
        let count = engine.sync_and_clear_dirty_chunks().unwrap();
        assert_eq!(count, 0);

        const N: u32 = 4096 + 1;
        let data = b"demo data";
        let checksum = crc32c::crc32c(data);
        for i in 0..N {
            engine.write(&i.to_be_bytes(), data, 0, checksum).unwrap();
        }

        let count = engine.sync_and_clear_dirty_chunks().unwrap();
        assert_eq!(count, N as u64);
    }

    #[test]
    fn test_dirty_chunk_check_on_load() {
        let target_dir = std::env::var_os("CARGO_TARGET_DIR")
            .map(std::path::PathBuf::from)
            .unwrap_or_else(|| std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("target"));
        std::fs::create_dir_all(&target_dir).unwrap();
        let dir = tempfile::tempdir_in(target_dir).unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            use_direct_io_for_wal: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write some actual chunks.
        let data1 = vec![1u8; 1024];
        let checksum1 = crc32c::crc32c(&data1);
        engine.write(b"chunk1", &data1, 0, checksum1).unwrap();

        let data2 = vec![2u8; 2048];
        let checksum2 = crc32c::crc32c(&data2);
        engine.write(b"chunk2", &data2, 0, checksum2).unwrap();

        // Manually add dirty chunk entries for testing.
        let mut write_batch = RocksDB::new_write_batch();
        engine
            .meta_store
            .add_dirty_chunk_mut(b"chunk1", &mut write_batch);
        engine
            .meta_store
            .add_dirty_chunk_mut(b"chunk2", &mut write_batch);
        engine
            .meta_store
            .add_dirty_chunk_mut(b"nonexistent", &mut write_batch);
        engine.meta_store.write(write_batch, true).unwrap();

        assert_eq!(engine.count_dirty_chunks().unwrap(), 3);

        // Check dirty chunks - data should be valid since we just wrote it.
        if let Err(e) = engine.check_dirty_chunks_on_load(true) {
            if e.to_string().contains("FIEMAP not supported") {
                return; // Skip test on filesystems without FIEMAP support.
            }
            panic!("unexpected error: {e}");
        }

        // After check, all chunks are cleared since:
        // - chunk1 and chunk2 were verified
        // - nonexistent chunk was deleted (considered resolved, no data integrity concern)
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);
    }

    #[test]
    fn test_dirty_chunk_check_inline_chunk() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            use_direct_io_for_wal: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write an inline chunk.
        let data = b"inline data".to_vec();
        let checksum = crc32c::crc32c(&data);
        let mut req = UpdateReq {
            length: data.len() as _,
            data: data.as_ptr() as _,
            checksum,
            inline_chunk: true,
            ..Default::default()
        };
        engine.update(b"inline_chunk", &mut req).unwrap();

        // Manually mark it as dirty.
        let mut write_batch = RocksDB::new_write_batch();
        engine
            .meta_store
            .add_dirty_chunk_mut(b"inline_chunk", &mut write_batch);
        engine.meta_store.write(write_batch, true).unwrap();

        // Check dirty chunks - inline chunks are skipped and cleared.
        engine.check_dirty_chunks_on_load(true).unwrap();

        // Inline chunk should be cleared
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);
    }

    #[test]
    fn test_dirty_chunk_empty_chunk() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            use_direct_io_for_wal: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write a chunk and then truncate it to 0.
        let data = vec![1u8; 1024];
        let checksum = crc32c::crc32c(&data);
        engine.write(b"chunk", &data, 0, checksum).unwrap();
        engine.truncate(b"chunk", 0).unwrap();

        // Manually mark it as dirty.
        let mut write_batch = RocksDB::new_write_batch();
        engine
            .meta_store
            .add_dirty_chunk_mut(b"chunk", &mut write_batch);
        engine.meta_store.write(write_batch, true).unwrap();

        // Check dirty chunks - empty chunks are verified (no data to read).
        engine.check_dirty_chunks_on_load(true).unwrap();

        // Empty chunk should be cleared
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);
    }

    #[test]
    fn test_dirty_chunk_checksum_mismatched() {
        let target_dir = std::env::var_os("CARGO_TARGET_DIR")
            .map(std::path::PathBuf::from)
            .unwrap_or_else(|| std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("target"));
        std::fs::create_dir_all(&target_dir).unwrap();
        let dir = tempfile::tempdir_in(target_dir).unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            use_direct_io_for_wal: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write a chunk and then truncate it to 0.
        let data = vec![1u8; 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = engine.write(b"chunk", &data, 0, checksum).unwrap();

        chunk.pwrite(b"coruppted", 0, false).unwrap();
        drop(engine);

        let engine = Engine::open(&config).unwrap();
        // Check dirty chunks - corrupted data should cause checksum mismatch.
        let err = engine.check_dirty_chunks_on_load(true).unwrap_err();
        let err_str = err.to_string();
        if err_str.contains("FIEMAP not supported") {
            return; // Skip test on filesystems without FIEMAP support.
        }
        assert_eq!(err_str, "ChecksumMismatch(\"chunk 6368756E6B checksum mismatch: expected 6A3E2D83, actual 13E64445\")");

        engine.check_dirty_chunks_on_load(false).unwrap();
    }

    #[test]
    fn test_dirty_chunk_move_chunk_marks_dirty() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            use_direct_io_for_wal: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let data = vec![1u8; 1024];
        let checksum = crc32c::crc32c(&data);
        engine.write(b"chunk1", &data, 0, checksum).unwrap();

        let _ = engine.sync_and_clear_dirty_chunks().unwrap();
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);

        let moved_chunk = engine.move_chunk(b"chunk1", None).unwrap().unwrap();

        assert_eq!(engine.count_dirty_chunks().unwrap(), 1);

        let mut buf = vec![0u8; 1024];
        moved_chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(buf, data);

        let count = engine.sync_and_clear_dirty_chunks().unwrap();
        assert_eq!(count, 1);
        assert_eq!(engine.count_dirty_chunks().unwrap(), 0);
    }

    #[test]
    fn test_engine_lru_eviction() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            meta_cache_max_size: 1,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        const N: usize = 512;
        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..N {
            data.fill(i as u8);
            let checksum = crc32c::crc32c(&data);
            let chunk = engine.write(&i.to_le_bytes(), &data, 0, checksum).unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
        }

        assert!(engine.meta_cache.len() < N);

        // Verify all 512 chunks are still readable despite LRU cache size of 1.
        let mut buf = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..N {
            let chunk = engine.get(&i.to_le_bytes()).unwrap().unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
            chunk.pread(&mut buf, 0, false).unwrap();
            assert!(buf.iter().all(|&v| v == i as u8));
            assert_eq!(
                chunk.meta().checksum,
                crc32c::crc32c(&[i as u8; CHUNK_SIZE_SMALL.0 as _])
            );
        }

        let mut chunks = vec![];
        for i in 0..N {
            data.fill(255 - i as u8);
            let chunk = engine
                .update_chunk(
                    &i.to_le_bytes(),
                    &mut UpdateReq {
                        length: data.len() as _,
                        data: data.as_ptr() as _,
                        without_checksum: true,
                        ..Default::default()
                    },
                )
                .unwrap();
            chunks.push(chunk);
        }

        engine
            .commit_chunks(chunks, true, &mut RocksDBMetrics::default())
            .unwrap();

        // Verify all 512 chunks are still readable despite LRU cache size of 1.
        let mut buf = create_aligned_vec(CHUNK_SIZE_SMALL);
        for i in 0..N {
            let chunk = engine.get(&i.to_le_bytes()).unwrap().unwrap();
            assert_eq!(chunk.meta().chunk_ver, 2);
            chunk.pread(&mut buf, 0, false).unwrap();
            assert!(buf.iter().all(|&v| v == 255 - i as u8));
        }

        // Update all chunks with inline data.
        assert_eq!(engine.batch_remove([], u64::MAX).unwrap(), N as u64);
        assert_eq!(engine.used_size().position_count, 0);

        let mut chunks = vec![];
        let mut data = create_aligned_vec(CHUNK_SIZE_INLINE);
        for i in 0..N {
            data.fill(255 - i as u8);
            let chunk = engine
                .update_chunk(
                    &i.to_le_bytes(),
                    &mut UpdateReq {
                        length: data.len() as _,
                        data: data.as_ptr() as _,
                        without_checksum: true,
                        inline_chunk: true,
                        ..Default::default()
                    },
                )
                .unwrap();
            chunks.push(chunk);
        }

        engine
            .commit_chunks(chunks, true, &mut RocksDBMetrics::default())
            .unwrap();

        // Verify all 512 chunks are still readable despite LRU cache size of 1.
        for i in 0..N {
            let chunk = engine.get(&i.to_le_bytes()).unwrap().unwrap();
            assert_eq!(chunk.meta().chunk_ver, 1);
            assert!(chunk.is_inline());
            assert_eq!(
                chunk.meta().inline_data.as_deref(),
                Some(vec![255 - i as u8; data.len()].as_ref())
            )
        }
        assert_eq!(engine.used_size().position_count, 0);

        assert_eq!(engine.batch_remove([], u64::MAX).unwrap(), N as u64);
    }

    #[test]
    fn test_engine_pending_chunk() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            meta_cache_max_size: 1,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write a chunk and do not commit it.
        let mut data = create_aligned_vec(CHUNK_SIZE_SMALL);
        data.fill(233);
        let chunk = engine
            .update_chunk(
                b"demo",
                &mut UpdateReq {
                    length: data.len() as _,
                    data: data.as_ptr() as _,
                    without_checksum: true,
                    ..Default::default()
                },
            )
            .unwrap();
        let chunk_pos = chunk.meta().pos;
        drop(chunk);

        let chunk = engine
            .update_chunk(
                b"demo2",
                &mut UpdateReq {
                    length: data.len() as _,
                    data: data.as_ptr() as _,
                    without_checksum: true,
                    ..Default::default()
                },
            )
            .unwrap();
        assert_eq!(chunk.meta().pos, chunk_pos);
    }

    #[test]
    fn test_engine_access_timestamp_batch_get() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write a chunk.
        let chunk_id = b"access_ts_chunk";
        let data = b"hello";
        let checksum = crc32c::crc32c(data);
        let chunk = engine.write(chunk_id, data, 0, checksum).unwrap();

        // Chunk should have access_timestamp set (non-zero, set via update_meta).
        let write_ts = chunk.meta().access_timestamp;
        assert_ne!(write_ts, AccessTimestamp::default());
        // Both primary_ts and secondary_ts should be set on write.
        assert_ne!(write_ts.primary_ts(), 0);
        assert_ne!(write_ts.secondary_ts(), 0);

        std::thread::sleep(std::time::Duration::from_secs(1));

        // batch_get with no update flags should not update anything.
        let mut chunk_map = BTreeMap::new();
        chunk_map.insert(chunk_id.as_slice(), (GetOption::default(), None));
        engine.batch_get(&mut chunk_map, false).unwrap();
        assert!(chunk_map[chunk_id.as_slice()].1.is_some());

        // The returned chunk should still have the write-time access_timestamp.
        let returned = chunk_map[chunk_id.as_slice()].1.as_ref().unwrap();
        assert_eq!(returned.meta().access_timestamp, write_ts);

        // batch_get with update_primary_ts=true should keep primary_ts >= write_ts.primary_ts().
        let primary_opt = GetOption {
            update_primary_ts: true,
            ..Default::default()
        };
        let mut chunk_map = BTreeMap::new();
        chunk_map.insert(chunk_id.as_slice(), (primary_opt, None));
        engine.batch_get(&mut chunk_map, false).unwrap();
        let returned = chunk_map[chunk_id.as_slice()].1.as_ref().unwrap();
        assert!(returned.meta().access_timestamp.primary_ts() >= write_ts.primary_ts());

        // batch_get with update_secondary_ts=true.
        let secondary_opt = GetOption {
            update_secondary_ts: true,
            ..Default::default()
        };
        let mut chunk_map = BTreeMap::new();
        chunk_map.insert(chunk_id.as_slice(), (secondary_opt, None));
        engine.batch_get(&mut chunk_map, false).unwrap();
        let returned = chunk_map[chunk_id.as_slice()].1.as_ref().unwrap();
        assert!(returned.meta().access_timestamp.secondary_ts() >= write_ts.secondary_ts());

        // batch_get with both flags.
        let both_opt = GetOption {
            update_primary_ts: true,
            update_secondary_ts: true,
        };
        let mut chunk_map = BTreeMap::new();
        chunk_map.insert(chunk_id.as_slice(), (both_opt, None));
        chunk_map.insert(b"dummy chunk", (both_opt, None));
        engine.batch_get(&mut chunk_map, false).unwrap();
        let returned = chunk_map[chunk_id.as_slice()].1.as_ref().unwrap();
        let ts = returned.meta().access_timestamp;
        assert!(ts.primary_ts() >= write_ts.primary_ts());
        assert!(ts.secondary_ts() >= write_ts.secondary_ts());

        // Reload from RocksDB (bypass cache) and verify access_timestamp is preserved.
        drop(engine);
        let engine = Engine::open(&config).unwrap();
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        let final_ts = chunk.meta().access_timestamp;
        assert_ne!(final_ts.primary_ts(), 0);
        assert_ne!(final_ts.secondary_ts(), 0);
    }

    #[test]
    fn test_engine_access_timestamp_remove_cleanup() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write a chunk - update_meta sets access_timestamp with both primary_ts and secondary_ts.
        let chunk_id = b"rm_ts_chunk";
        let data = b"world";
        let checksum = crc32c::crc32c(data);
        let chunk = engine.write(chunk_id, data, 0, checksum).unwrap();
        assert_ne!(chunk.meta().access_timestamp, AccessTimestamp::default());

        // Manually write a known access_timestamp to the separate prefix.
        let ts = AccessTimestamp::new(999, 888);
        let mut write_batch = RocksDB::new_write_batch();
        engine.meta_store.update_access_timestamp_mut(
            chunk_id,
            chunk.meta().access_timestamp,
            ts,
            5,
            &mut write_batch,
        );
        engine.meta_store.write(write_batch, false).unwrap();
        assert_eq!(
            engine.meta_store.get_access_timestamp(chunk_id).unwrap(),
            (ts, 5)
        );

        // Remove the chunk.
        engine.remove(chunk_id).unwrap();

        // The separate access_timestamp key should be cleaned up.
        assert_eq!(
            engine.meta_store.get_access_timestamp(chunk_id).unwrap(),
            (AccessTimestamp::default(), 0)
        );

        // The chunk should be gone.
        assert!(engine.get(chunk_id).unwrap().is_none());
    }

    #[test]
    fn test_engine_max_access_timestamp() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"mat_chunk";
        let data = b"test";
        let checksum = crc32c::crc32c(data);
        let chunk = engine.write(chunk_id, data, 0, checksum).unwrap();
        // access_timestamp is set to the current time on write, so both components are > 0.
        let ts = chunk.meta().access_timestamp;
        assert_ne!(ts, AccessTimestamp::default());

        let new_data = b"data";
        let new_checksum = crc32c::crc32c(new_data);

        // Exact match: max == meta → both components equal, should succeed.
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum: new_checksum,
                    length: new_data.len() as _,
                    offset: 0,
                    data: new_data.as_ptr() as u64,
                    max_access_timestamp: ts.as_u64(),
                    ..Default::default()
                },
            )
            .unwrap();

        // max > meta: both components strictly above the chunk's timestamp → succeed.
        let generous_max = AccessTimestamp::new(u32::MAX, u32::MAX);
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum: new_checksum,
                    length: new_data.len() as _,
                    offset: 0,
                    data: new_data.as_ptr() as u64,
                    max_access_timestamp: generous_max.as_u64(),
                    ..Default::default()
                },
            )
            .unwrap();

        // primary_ts too small: meta.primary_ts > max.primary_ts → fail.
        let max_low_primary = AccessTimestamp::new(0, u32::MAX);
        let result = engine.update(
            chunk_id,
            &mut UpdateReq {
                checksum: new_checksum,
                length: new_data.len() as _,
                offset: 0,
                data: new_data.as_ptr() as u64,
                max_access_timestamp: max_low_primary.as_u64(),
                ..Default::default()
            },
        );
        assert!(matches!(
            result,
            Err(Error::ChunkAccessTimestampMismatch(_))
        ));

        // secondary_ts too small: meta.secondary_ts > max.secondary_ts → fail.
        let max_low_secondary = AccessTimestamp::new(u32::MAX, 0);
        let result = engine.update(
            chunk_id,
            &mut UpdateReq {
                checksum: new_checksum,
                length: new_data.len() as _,
                offset: 0,
                data: new_data.as_ptr() as u64,
                max_access_timestamp: max_low_secondary.as_u64(),
                ..Default::default()
            },
        );
        assert!(matches!(
            result,
            Err(Error::ChunkAccessTimestampMismatch(_))
        ));

        // max_access_timestamp=0 disables the check entirely → always succeed.
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum: new_checksum,
                    length: new_data.len() as _,
                    offset: 0,
                    data: new_data.as_ptr() as u64,
                    max_access_timestamp: 0,
                    ..Default::default()
                },
            )
            .unwrap();
    }

    #[test]
    fn test_engine_max_access_timestamp_nonexistent() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // A non-existent chunk has access_timestamp = (0, 0), which satisfies
        // any non-zero max bound (0 <= anything), so the write should succeed.
        let chunk_id = b"nonexistent";
        let data = b"test";
        let checksum = crc32c::crc32c(data);
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum,
                    length: data.len() as _,
                    offset: 0,
                    data: data.as_ptr() as u64,
                    max_access_timestamp: AccessTimestamp::new(1, 1).as_u64(),
                    ..Default::default()
                },
            )
            .unwrap();
    }

    #[test]
    fn test_tag_match_or_create() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"chunk";
        let data = b"hello";
        let checksum = crc32c::crc32c(data);

        // 1. Chunk does not exist yet: tag_match_or_create=true should allow the write even
        //    though expected_tag cannot possibly match (chunk has no etag).
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    length: data.len() as _,
                    offset: 0,
                    data: data.as_ptr() as u64,
                    checksum,
                    expected_tag: b"any_tag",
                    tag_match_or_create: true,
                    ..Default::default()
                },
            )
            .unwrap();

        // Confirm the chunk was actually created with the expected content.
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        let mut buf = [0u8; 5];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, data);

        // 2. Chunk now exists: tag_match_or_create=true with the correct etag should succeed.
        let etag: Vec<u8> = chunk.meta().etag.as_slice().to_vec();
        let data2 = b"world";
        let checksum2 = crc32c::crc32c(data2);
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    length: data2.len() as _,
                    offset: 0,
                    data: data2.as_ptr() as u64,
                    checksum: checksum2,
                    is_put: true,
                    expected_tag: unsafe { std::mem::transmute::<&[u8], &[u8]>(etag.as_slice()) },
                    tag_match_or_create: true,
                    ..Default::default()
                },
            )
            .unwrap();

        // 3. Chunk exists: tag_match_or_create=true with a *wrong* etag must still fail.
        let err = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    length: data2.len() as _,
                    offset: 0,
                    data: data2.as_ptr() as u64,
                    checksum: checksum2,
                    expected_tag: b"wrong_tag",
                    tag_match_or_create: true,
                    ..Default::default()
                },
            )
            .unwrap_err();
        assert!(matches!(err, Error::ChunkETagMismatch(_)));

        // 4. Chunk does not exist + tag_match_or_create=false (default): must still fail.
        let err = engine
            .update(
                b"nonexistent",
                &mut UpdateReq {
                    length: data.len() as _,
                    offset: 0,
                    data: data.as_ptr() as u64,
                    checksum,
                    expected_tag: b"any_tag",
                    tag_match_or_create: false,
                    ..Default::default()
                },
            )
            .unwrap_err();
        assert!(matches!(err, Error::ChunkETagMismatch(_)));
    }

    #[test]
    fn test_engine_access_timestamp_query_chunks() {
        let dir = tempfile::tempdir().unwrap();

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write multiple chunks.
        for i in 0u32..5 {
            let chunk_id = i.to_be_bytes();
            let data = vec![i as u8; 64];
            let checksum = crc32c::crc32c(&data);
            engine.write(&chunk_id, &data, 0, checksum).unwrap();
        }

        std::thread::sleep(std::time::Duration::from_secs(1));

        // Update access_timestamp for chunk 2 via batch_get with primary_ts.
        let chunk_id_2 = 2u32.to_be_bytes();
        let primary_opt = GetOption {
            update_primary_ts: true,
            ..Default::default()
        };
        let mut chunk_map = BTreeMap::new();
        chunk_map.insert(chunk_id_2.as_slice(), (primary_opt, None));
        engine.batch_get(&mut chunk_map, false).unwrap();

        // query_chunks should return the updated access_timestamp for chunk 2.
        let chunks = engine.query_chunks([], [0x80], u64::MAX).unwrap();
        for (chunk_id, meta) in &chunks {
            if chunk_id.as_ref() == chunk_id_2.as_slice() {
                assert_ne!(meta.access_timestamp.primary_ts(), 0);
            }
        }
    }

    /// Helper: write a chunk using exact_chunk_size via UpdateReq.
    fn write_exact(
        engine: &Engine,
        chunk_id: &[u8],
        data: &[u8],
        offset: u32,
        checksum: u32,
    ) -> Result<ChunkArc> {
        engine.update(
            chunk_id,
            &mut UpdateReq {
                checksum,
                length: data.len() as _,
                offset,
                data: data.as_ptr() as u64,
                exact_chunk_size: true,
                ..Default::default()
            },
        )
    }

    /// Basic exact size-class: write, read back, verify chunk_size and data.
    #[test]
    fn test_exact_chunk_write_read() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // 100 KiB data -> chunk_size should be exactly 100 KiB (already 4K-aligned).
        let data = vec![0xABu8; 100 * 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = write_exact(&engine, b"chunk01", &data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
        assert_eq!(chunk.meta().len, 100 * 1024);
        assert_eq!(chunk.meta().checksum, checksum);
        assert_eq!(chunk.meta().chunk_ver, 1);

        // Read back and verify data integrity.
        let chunk = engine.get(b"chunk01").unwrap().unwrap();
        let mut buf = vec![0u8; 100 * 1024];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&v| v == 0xAB));
        assert_eq!(chunk.meta().checksum, crc32c::crc32c(&buf));
    }

    /// Exact size-class: non-4K-aligned data size gets rounded up.
    #[test]
    fn test_exact_chunk_alignment() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // 101 KiB data -> should be rounded up to 104 KiB chunk.
        let data = vec![0xCDu8; 101 * 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = write_exact(&engine, b"chunk01", &data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(104));
        assert_eq!(chunk.meta().len, 101 * 1024);

        // 50 KiB data -> rounded up to 52 KiB, uses exact allocator (>= 32 KiB minimum).
        let data = vec![0xEFu8; 50 * 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = write_exact(&engine, b"chunk02", &data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(52));

        // Exactly 64 KiB -> power of two, should use standard allocator.
        let data = vec![0x11u8; 64 * 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = write_exact(&engine, b"chunk03", &data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), CHUNK_SIZE_SMALL);

        // 260 KiB data (already 4K-aligned, non-power-of-two).
        let data = vec![0x22u8; 260 * 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = write_exact(&engine, b"chunk04", &data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(260));
    }

    /// Exact size-class: power-of-two sizes should use the standard allocator, not exact.
    #[test]
    fn test_exact_chunk_power_of_two_fallback() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let sizes_and_expected = [
            (64 * 1024, CHUNK_SIZE_SMALL),
            (128 * 1024, Size::kibibyte(128)),
            (256 * 1024, Size::kibibyte(256)),
            (512 * 1024, CHUNK_SIZE_NORMAL),
            (1024 * 1024, Size::mebibyte(1)),
        ];

        for (i, (data_size, expected_chunk_size)) in sizes_and_expected.iter().enumerate() {
            let data = vec![i as u8; *data_size];
            let checksum = crc32c::crc32c(&data);
            let chunk =
                write_exact(&engine, &(i as u32).to_le_bytes(), &data, 0, checksum).unwrap();
            assert_eq!(
                chunk.meta().pos.chunk_size(),
                *expected_chunk_size,
                "data_size={data_size} expected chunk_size={expected_chunk_size}"
            );
        }

        // No exact allocators should have been created since all sizes are power-of-two.
        assert!(engine.allocators.exact.is_empty());
    }

    /// Exact size-class: multiple writes to same size share the allocator.
    #[test]
    fn test_exact_chunk_allocator_reuse() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write 10 chunks of 100 KiB each.
        for i in 0u32..10 {
            let data = vec![i as u8; 100 * 1024];
            let checksum = crc32c::crc32c(&data);
            let chunk = write_exact(&engine, &i.to_le_bytes(), &data, 0, checksum).unwrap();
            assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
        }

        // Only one exact allocator should exist.
        assert_eq!(engine.allocators.exact.len(), 1);
        assert!(engine.allocators.exact.contains_key(&Size::kibibyte(100)));

        // All chunks should be in the same group.
        for i in 0u32..10 {
            let chunk = engine.get(&i.to_le_bytes()).unwrap().unwrap();
            assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
            assert_eq!(chunk.meta().pos.group(), 0);
            assert_eq!(chunk.meta().pos.index(), i as u8);
        }
    }

    /// Exact size-class: copy_on_write triggered by overwrite at offset 0.
    #[test]
    fn test_exact_chunk_copy_on_write() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write 100 KiB chunk.
        let data1 = vec![0xAAu8; 100 * 1024];
        let checksum1 = crc32c::crc32c(&data1);
        let chunk = write_exact(&engine, b"cow_test", &data1, 0, checksum1).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
        let old_pos = chunk.meta().pos;

        // Overwrite at offset 0 with same size data -> triggers copy_on_write.
        let data2 = vec![0xBBu8; 100 * 1024];
        let checksum2 = crc32c::crc32c(&data2);
        let chunk = write_exact(&engine, b"cow_test", &data2, 0, checksum2).unwrap();
        // With exact_chunk_size, the new chunk should still be 100 KiB.
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
        assert_eq!(chunk.meta().len, 100 * 1024);
        assert_eq!(chunk.meta().checksum, checksum2);
        assert_eq!(chunk.meta().chunk_ver, 2);
        // Position should have changed (new allocation from COW).
        assert_ne!(chunk.meta().pos, old_pos);

        // Read back and verify new data.
        let mut buf = vec![0u8; 100 * 1024];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&v| v == 0xBB));
    }

    /// Exact size-class: copy_on_write when overwrite size exceeds capacity.
    #[test]
    fn test_exact_chunk_cow_size_change() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write 100 KiB chunk.
        let data1 = vec![0x11u8; 100 * 1024];
        let checksum1 = crc32c::crc32c(&data1);
        let chunk = write_exact(&engine, b"grow", &data1, 0, checksum1).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));

        // Overwrite with 200 KiB data -> exceeds capacity, triggers COW with new size.
        let data2 = vec![0x22u8; 200 * 1024];
        let checksum2 = crc32c::crc32c(&data2);
        let chunk = write_exact(&engine, b"grow", &data2, 0, checksum2).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(200));
        assert_eq!(chunk.meta().len, 200 * 1024);
        assert_eq!(chunk.meta().chunk_ver, 2);

        // Verify data.
        let mut buf = vec![0u8; 200 * 1024];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&v| v == 0x22));
    }

    /// Exact size-class: remove and verify space is reclaimed.
    #[test]
    fn test_exact_chunk_remove() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let size_100k = Size::kibibyte(100);
        let group_size = size_100k * GroupId::COUNT as u64;

        // Write a chunk.
        let data = vec![0xFFu8; 100 * 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = write_exact(&engine, b"remove_me", &data, 0, checksum).unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), size_100k);

        // used_size should reflect the allocation.
        let used = engine.used_size();
        assert_eq!(used.allocated_size, group_size);
        assert_eq!(used.reserved_size, group_size - size_100k);

        // Remove the chunk.
        drop(chunk);
        engine.remove(b"remove_me").unwrap();
        assert!(engine.get(b"remove_me").unwrap().is_none());

        let used = engine.used_size();
        assert_eq!(used.reserved_size, group_size);
    }

    /// Exact size-class: restart recovery - data persists across engine restarts.
    #[test]
    fn test_exact_chunk_restart_recovery() {
        let dir = tempfile::tempdir().unwrap();

        let chunk_id = b"persist_me";
        let data = vec![0x42u8; 100 * 1024];
        let checksum = crc32c::crc32c(&data);

        // Phase 1: Write chunk with exact size-class.
        {
            let config = EngineConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();
            let chunk = write_exact(&engine, chunk_id, &data, 0, checksum).unwrap();
            assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
            assert!(engine.allocators.exact.contains_key(&Size::kibibyte(100)));
        }

        // Phase 2: Reopen engine and verify chunk is recovered.
        {
            let config = EngineConfig {
                path: dir.path().into(),
                create: false,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();

            // Exact allocator should be recovered from disk.
            assert!(engine.allocators.exact.contains_key(&Size::kibibyte(100)));

            // Chunk should be readable.
            let chunk = engine.get(chunk_id).unwrap().unwrap();
            assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
            assert_eq!(chunk.meta().len, 100 * 1024);
            assert_eq!(chunk.meta().checksum, checksum);
            assert_eq!(chunk.meta().chunk_ver, 1);

            // Read back and verify data.
            let mut buf = vec![0u8; 100 * 1024];
            chunk.pread(&mut buf, 0, false).unwrap();
            assert!(buf.iter().all(|&v| v == 0x42));
        }
    }

    /// Exact size-class: coexistence with standard size-class chunks.
    #[test]
    fn test_exact_chunk_coexist_with_standard() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write a standard chunk (not exact).
        let data_std = vec![0x11u8; 100 * 1024];
        let checksum_std = crc32c::crc32c(&data_std);
        let chunk_std = engine
            .write(b"standard", &data_std, 0, checksum_std)
            .unwrap();
        // Standard path: 100KiB -> next_power_of_two = 128KiB.
        assert_eq!(chunk_std.meta().pos.chunk_size(), Size::kibibyte(128));

        // Write an exact chunk with same data size.
        let data_exact = vec![0x22u8; 100 * 1024];
        let checksum_exact = crc32c::crc32c(&data_exact);
        let chunk_exact = write_exact(&engine, b"exact", &data_exact, 0, checksum_exact).unwrap();
        // Exact path: 100KiB (4K-aligned, stays at 100KiB).
        assert_eq!(chunk_exact.meta().pos.chunk_size(), Size::kibibyte(100));

        // Both should be independently readable.
        let mut buf = vec![0u8; 100 * 1024];
        let c = engine.get(b"standard").unwrap().unwrap();
        c.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&v| v == 0x11));

        let c = engine.get(b"exact").unwrap().unwrap();
        c.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&v| v == 0x22));

        // Used size should include both.
        let used = engine.used_size();
        assert!(used.allocated_size > Size::zero());

        // count_chunk_sizes should include both 128KiB (standard) and 100KiB (exact).
        let sizes = engine.count_chunk_sizes();
        assert!(sizes
            .iter()
            .any(|(s, u)| *s == Size::kibibyte(128) && u.allocated_size > Size::zero()));
        assert!(sizes
            .iter()
            .any(|(s, u)| *s == Size::kibibyte(100) && u.allocated_size > Size::zero()));
    }

    /// Exact size-class: multiple different exact sizes in one engine.
    #[test]
    fn test_exact_chunk_multiple_sizes() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // Write chunks of various non-power-of-two sizes.
        let test_sizes: &[usize] = &[100 * 1024, 200 * 1024, 300 * 1024, 500 * 1024, 700 * 1024];
        for (i, &size) in test_sizes.iter().enumerate() {
            let data = vec![i as u8; size];
            let checksum = crc32c::crc32c(&data);
            let chunk =
                write_exact(&engine, &(i as u32).to_le_bytes(), &data, 0, checksum).unwrap();
            let expected_chunk_size = Size::new((size as u64).div_ceil(4096) * 4096);
            assert_eq!(
                chunk.meta().pos.chunk_size(),
                expected_chunk_size,
                "data_size={size} expected={expected_chunk_size}"
            );
        }

        // Should have 5 exact allocators (none of these sizes are powers of two).
        assert_eq!(engine.allocators.exact.len(), 5);

        // Verify all data is readable.
        for (i, &size) in test_sizes.iter().enumerate() {
            let chunk = engine.get(&(i as u32).to_le_bytes()).unwrap().unwrap();
            assert_eq!(chunk.meta().len as usize, size);
            let mut buf = vec![0u8; size];
            chunk.pread(&mut buf, 0, false).unwrap();
            assert!(buf.iter().all(|&v| v == i as u8));
        }
    }

    /// Exact size-class: concurrent writes to different exact sizes.
    #[test]
    fn test_exact_chunk_concurrent() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let engine_arc = Arc::new(engine);
        let handles: Vec<_> = (0..4u32)
            .map(|thread_id| {
                let engine = engine_arc.clone();
                std::thread::spawn(move || {
                    // Each thread writes 10 chunks of a unique size.
                    let data_size = (100 + thread_id as usize * 50) * 1024;
                    for i in 0u32..10 {
                        let chunk_id = format!("t{thread_id}_c{i}");
                        let data = vec![thread_id as u8; data_size];
                        let checksum = crc32c::crc32c(&data);
                        let chunk = engine
                            .update(
                                chunk_id.as_bytes(),
                                &mut UpdateReq {
                                    checksum,
                                    length: data.len() as _,
                                    offset: 0,
                                    data: data.as_ptr() as u64,
                                    exact_chunk_size: true,
                                    ..Default::default()
                                },
                            )
                            .unwrap();
                        let expected_size = Size::new((data_size as u64).div_ceil(4096) * 4096);
                        assert_eq!(chunk.meta().pos.chunk_size(), expected_size);
                    }
                })
            })
            .collect();

        for h in handles {
            h.join().unwrap();
        }

        // Should have 4 exact allocators (100K, 150K, 200K, 250K — but 150K rounds to 152K, etc.)
        // 100 KiB, 150 KiB -> 152 KiB, 200 KiB, 250 KiB -> 252 KiB
        // 200 KiB is exact. 100 KiB is exact.
        assert_eq!(engine_arc.allocators.exact.len(), 4);

        // Verify all data.
        for thread_id in 0..4u32 {
            let data_size = (100 + thread_id as usize * 50) * 1024;
            for i in 0u32..10 {
                let chunk_id = format!("t{thread_id}_c{i}");
                let chunk = engine_arc.get(chunk_id.as_bytes()).unwrap().unwrap();
                assert_eq!(chunk.meta().len as usize, data_size);
                let mut buf = vec![0u8; data_size];
                chunk.pread(&mut buf, 0, false).unwrap();
                assert!(buf.iter().all(|&v| v == thread_id as u8));
            }
        }
    }

    /// Exact size-class: move_chunk works correctly.
    #[test]
    fn test_exact_chunk_move() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let data = vec![0xCCu8; 100 * 1024];
        let checksum = crc32c::crc32c(&data);
        let chunk = write_exact(&engine, b"moveme", &data, 0, checksum).unwrap();
        let old_pos = chunk.meta().pos;
        assert_eq!(old_pos.chunk_size(), Size::kibibyte(100));
        drop(chunk);

        // Move the chunk to a new position.
        let new_chunk = engine.move_chunk(b"moveme", None).unwrap().unwrap();
        assert_eq!(new_chunk.meta().pos.chunk_size(), Size::kibibyte(100));
        assert_ne!(new_chunk.meta().pos, old_pos);

        // Data should be intact.
        let mut buf = vec![0u8; 100 * 1024];
        new_chunk.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&v| v == 0xCC));
        assert_eq!(new_chunk.meta().checksum, checksum);
    }

    /// Exact size-class: checksum mismatch error handling.
    #[test]
    fn test_exact_chunk_checksum_mismatch() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let data = vec![0xAAu8; 100 * 1024];
        let checksum = crc32c::crc32c(&data);

        // Wrong checksum should fail.
        let err = write_exact(&engine, b"bad_cksum", &data, 0, checksum ^ 1).unwrap_err();
        assert!(matches!(err, Error::ChecksumMismatch(_)));

        // Correct checksum should succeed.
        write_exact(&engine, b"bad_cksum", &data, 0, checksum).unwrap();
    }

    /// Exact size-class: used_size is correctly tracked.
    #[test]
    fn test_exact_chunk_used_size_tracking() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let size_100k = Size::kibibyte(100);
        let group_size = size_100k * GroupId::COUNT as u64;

        assert_eq!(engine.used_size(), UsedSize::default());

        // Write first chunk -> allocates a group of 256 * 100KiB.
        let data = vec![0u8; 100 * 1024];
        let checksum = crc32c::crc32c(&data);
        write_exact(&engine, b"c1", &data, 0, checksum).unwrap();

        let used = engine.used_size();
        assert_eq!(used.allocated_size, group_size);
        assert_eq!(used.reserved_size, group_size - size_100k);

        // Write second chunk of same size -> same group, one more allocated.
        write_exact(&engine, b"c2", &data, 0, checksum).unwrap();

        let used = engine.used_size();
        assert_eq!(used.allocated_size, group_size);
        assert_eq!(used.reserved_size, group_size - size_100k * 2);

        // Remove both -> reserved goes back to full group size.
        engine.remove(b"c1").unwrap();
        engine.remove(b"c2").unwrap();

        let used = engine.used_size();
        assert_eq!(used.reserved_size, group_size);
    }

    #[test]
    fn test_is_put_replace_existing_chunk() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // 1. Write initial chunk with "hello world!" (12 bytes).
        let chunk_id = b"put_chunk";
        let data1 = b"hello world!";
        let checksum1 = crc32c::crc32c(data1);
        let chunk = engine.write(chunk_id, data1, 0, checksum1).unwrap();
        assert_eq!(chunk.meta().len, 12);
        assert_eq!(chunk.meta().chunk_ver, 1);

        // 2. PUT replace with shorter data "hi" (2 bytes).
        let data2 = b"hi";
        let checksum2 = crc32c::crc32c(data2);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    length: data2.len() as _,
                    offset: 0,
                    data: data2.as_ptr() as u64,
                    checksum: checksum2,
                    ..Default::default()
                },
            )
            .unwrap();

        // Verify: length should be 2 (not max(12, 2)), content should be "hi".
        assert_eq!(chunk.meta().len, 2);
        assert_eq!(chunk.meta().chunk_ver, 2);
        assert_eq!(chunk.meta().checksum, checksum2);

        let mut buf = [0u8; 2];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, b"hi");

        // 3. Re-read from engine cache and verify.
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert_eq!(chunk.meta().len, 2);
        let mut buf = [0u8; 2];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, b"hi");
    }

    #[test]
    fn test_is_put_replace_with_longer_data() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // 1. Write initial chunk with "ab" (2 bytes).
        let chunk_id = b"put_longer";
        let data1 = b"ab";
        let checksum1 = crc32c::crc32c(data1);
        let chunk = engine.write(chunk_id, data1, 0, checksum1).unwrap();
        assert_eq!(chunk.meta().len, 2);

        // 2. PUT replace with longer data "hello world!!!" (14 bytes).
        let data2 = b"hello world!!!";
        let checksum2 = crc32c::crc32c(data2);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    length: data2.len() as _,
                    offset: 0,
                    data: data2.as_ptr() as u64,
                    checksum: checksum2,
                    ..Default::default()
                },
            )
            .unwrap();

        assert_eq!(chunk.meta().len, 14);
        assert_eq!(chunk.meta().checksum, checksum2);

        let mut buf = [0u8; 14];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, b"hello world!!!");
    }

    #[test]
    fn test_is_put_on_nonexistent_chunk() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // PUT on a chunk that doesn't exist yet — should create it.
        let chunk_id = b"put_new";
        let data = b"brand new data";
        let checksum = crc32c::crc32c(data);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    length: data.len() as _,
                    offset: 0,
                    data: data.as_ptr() as u64,
                    checksum,
                    ..Default::default()
                },
            )
            .unwrap();

        assert_eq!(chunk.meta().len, 14);
        assert_eq!(chunk.meta().checksum, checksum);
        assert_eq!(chunk.meta().chunk_ver, 1);

        let mut buf = [0u8; 14];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, b"brand new data");
    }

    #[test]
    fn test_is_put_without_checksum() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        // 1. Write initial chunk.
        let chunk_id = b"put_no_cksum";
        let data1 = b"initial data here";
        let checksum1 = crc32c::crc32c(data1);
        engine.write(chunk_id, data1, 0, checksum1).unwrap();

        // 2. PUT replace with without_checksum.
        let data2 = b"replaced";
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    without_checksum: true,
                    length: data2.len() as _,
                    offset: 0,
                    data: data2.as_ptr() as u64,
                    ..Default::default()
                },
            )
            .unwrap();

        assert_eq!(chunk.meta().len, 8);
        assert_eq!(chunk.meta().checksum, crc32c::crc32c(data2));

        let mut buf = [0u8; 8];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, b"replaced");
    }

    #[test]
    fn test_is_put_multiple_replacements() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"put_multi";

        // Perform multiple PUT operations, each replacing the previous content entirely.
        let writes: &[&[u8]] = &[b"first", b"second longer data", b"3rd", b"fourth and final"];
        for (i, data) in writes.iter().enumerate() {
            let checksum = crc32c::crc32c(data);
            let chunk = engine
                .update(
                    chunk_id,
                    &mut UpdateReq {
                        is_put: true,
                        length: data.len() as _,
                        offset: 0,
                        data: data.as_ptr() as u64,
                        checksum,
                        ..Default::default()
                    },
                )
                .unwrap();

            assert_eq!(chunk.meta().len, data.len() as u32);
            assert_eq!(chunk.meta().checksum, checksum);
            assert_eq!(chunk.meta().chunk_ver, (i + 1) as u32);

            let got = engine.get(chunk_id).unwrap().unwrap();
            assert_eq!(got.meta().len, data.len() as u32);
            let mut buf = vec![0u8; data.len()];
            got.pread(&mut buf, 0, false).unwrap();
            assert_eq!(&buf, *data);
        }
    }

    #[test]
    fn test_is_put_with_aligned_data() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"put_aligned";

        // 1. Write initial aligned data.
        let mut data1 = create_aligned_vec(CHUNK_SIZE_SMALL);
        data1.fill(0xAA);
        let checksum1 = crc32c::crc32c(&data1);
        engine.write(chunk_id, &data1, 0, checksum1).unwrap();

        // 2. PUT replace with different aligned data (same size).
        let mut data2 = create_aligned_vec(CHUNK_SIZE_SMALL);
        data2.fill(0xBB);
        let checksum2 = crc32c::crc32c(&data2);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    length: data2.len() as _,
                    offset: 0,
                    data: data2.as_ptr() as u64,
                    checksum: checksum2,
                    ..Default::default()
                },
            )
            .unwrap();

        assert_eq!(chunk.meta().len, data2.len() as u32);
        assert_eq!(chunk.meta().checksum, checksum2);

        let mut buf = create_aligned_vec(CHUNK_SIZE_SMALL);
        chunk.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&b| b == 0xBB));

        // 3. PUT replace with smaller aligned data.
        let smaller_size = Size::from(4096u32);
        let mut data3 = create_aligned_vec(smaller_size);
        data3.fill(0xCC);
        let checksum3 = crc32c::crc32c(&data3);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    length: data3.len() as _,
                    offset: 0,
                    data: data3.as_ptr() as u64,
                    checksum: checksum3,
                    ..Default::default()
                },
            )
            .unwrap();

        assert_eq!(chunk.meta().len, 4096);
        assert_eq!(chunk.meta().checksum, checksum3);

        let mut buf = create_aligned_vec(smaller_size);
        chunk.pread(&mut buf, 0, false).unwrap();
        assert!(buf.iter().all(|&b| b == 0xCC));
    }

    #[test]
    fn test_is_put_default_false() {
        // Verify is_put defaults to false in UpdateReq.
        let req = UpdateReq::default();
        assert!(!req.is_put);

        // Verify normal write (without is_put) preserves old behavior:
        // writing at offset preserves earlier content.
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"default_put";
        let data1 = b"AAAA";
        engine
            .write(chunk_id, data1, 0, crc32c::crc32c(data1))
            .unwrap();

        // Normal write at offset 4 (append) — old content at [0,4) should be preserved.
        let data2 = b"BBBB";
        let chunk = engine
            .write(chunk_id, data2, 4, crc32c::crc32c(data2))
            .unwrap();
        assert_eq!(chunk.meta().len, 8);
        let mut buf = [0u8; 8];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, b"AAAABBBB");

        // With is_put=true at offset 0, only new data remains.
        let data3 = b"CC";
        let checksum3 = crc32c::crc32c(data3);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    length: data3.len() as _,
                    offset: 0,
                    data: data3.as_ptr() as u64,
                    checksum: checksum3,
                    ..Default::default()
                },
            )
            .unwrap();
        assert_eq!(chunk.meta().len, 2);
        let mut buf = [0u8; 2];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf, b"CC");
    }

    #[test]
    fn test_is_put_persists_across_restart() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        // 1. Write initial data and PUT replace.
        {
            let engine = Engine::open(&config).unwrap();
            let data1 = b"original long data here";
            engine
                .write(b"persist", data1, 0, crc32c::crc32c(data1))
                .unwrap();

            let data2 = b"short";
            let checksum2 = crc32c::crc32c(data2);
            engine
                .update(
                    b"persist",
                    &mut UpdateReq {
                        is_put: true,
                        length: data2.len() as _,
                        offset: 0,
                        data: data2.as_ptr() as u64,
                        checksum: checksum2,
                        ..Default::default()
                    },
                )
                .unwrap();
        }

        // 2. Reopen engine and verify data persisted.
        {
            let config = EngineConfig {
                path: dir.path().into(),
                create: false,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();
            let chunk = engine.get(b"persist").unwrap().unwrap();
            assert_eq!(chunk.meta().len, 5);
            assert_eq!(chunk.meta().checksum, crc32c::crc32c(b"short"));
            let mut buf = [0u8; 5];
            chunk.pread(&mut buf, 0, false).unwrap();
            assert_eq!(&buf, b"short");
        }
    }

    #[test]
    fn test_is_put_checksum_mismatch() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"put_cksum_err";
        let data1 = b"some data";
        engine
            .write(chunk_id, data1, 0, crc32c::crc32c(data1))
            .unwrap();

        // PUT with wrong checksum should fail.
        let data2 = b"new data";
        let wrong_checksum = 0xDEADBEEF;
        let result = engine.update(
            chunk_id,
            &mut UpdateReq {
                is_put: true,
                length: data2.len() as _,
                offset: 0,
                data: data2.as_ptr() as u64,
                checksum: wrong_checksum,
                ..Default::default()
            },
        );
        assert!(result.is_err());
        assert!(matches!(result.unwrap_err(), Error::ChecksumMismatch(_)));

        // Verify original data is intact.
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert_eq!(chunk.meta().len, 9);
    }

    #[test]
    fn test_is_put_with_nonzero_offset() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"put_offset";

        // 1. Write initial chunk: "AAAAAAAAAAAA" (12 bytes).
        let data1 = b"AAAAAAAAAAAA";
        engine
            .write(chunk_id, data1, 0, crc32c::crc32c(data1))
            .unwrap();

        // 2. PUT with offset=4 and data "BBBB" (4 bytes).
        //    Expected result: [0x00 * 4] + "BBBB", total length = 8.
        //    The old content "AAAA..." is NOT preserved — [0, offset) is zero-filled.
        let data2 = b"BBBB";
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    without_checksum: true,
                    length: data2.len() as _,
                    offset: 4,
                    data: data2.as_ptr() as u64,
                    ..Default::default()
                },
            )
            .unwrap();

        // Length is offset + data.len() = 4 + 4 = 8, NOT max(12, 8).
        assert_eq!(chunk.meta().len, 8);

        let mut buf = [0u8; 8];
        chunk.pread(&mut buf, 0, false).unwrap();
        // [0, 4) should be zeros (not old "AAAA"), [4, 8) should be "BBBB".
        assert_eq!(&buf[..4], &[0u8; 4]);
        assert_eq!(&buf[4..], b"BBBB");
        assert_eq!(chunk.meta().checksum, crc32c::crc32c(&buf));

        // 3. Verify re-read from engine.
        let chunk = engine.get(chunk_id).unwrap().unwrap();
        assert_eq!(chunk.meta().len, 8);
        let mut buf = [0u8; 8];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf[..4], &[0u8; 4]);
        assert_eq!(&buf[4..], b"BBBB");

        // 4. Contrast with normal write (is_put=false) at offset — old content preserved.
        //    First reset with a PUT.
        let data3 = b"CCCCCCCCCCCC";
        engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_put: true,
                    without_checksum: true,
                    length: data3.len() as _,
                    offset: 0,
                    data: data3.as_ptr() as u64,
                    ..Default::default()
                },
            )
            .unwrap();

        //    Normal write at offset 4: old [0,4) "CCCC" should be preserved.
        let data4 = b"DDDD";
        let chunk = engine
            .write(chunk_id, data4, 4, crc32c::crc32c(data4))
            .unwrap();
        assert_eq!(chunk.meta().len, 12); // max(12, 4+4) = 12
        let mut buf = [0u8; 8];
        chunk.pread(&mut buf, 0, false).unwrap();
        assert_eq!(&buf[..4], b"CCCC"); // old content preserved
        assert_eq!(&buf[4..], b"DDDD");
    }

    /// Test that UpdateReq.access_timestamp overrides the default wall-clock timestamp.
    #[test]
    fn test_engine_write_with_access_timestamp() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"ts_chunk";
        let data = b"hello";
        let checksum = crc32c::crc32c(data);

        // Write a new chunk with a specific access_timestamp.
        let requested_ts = AccessTimestamp::new(1000, 2000);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum,
                    length: data.len() as _,
                    data: data.as_ptr() as u64,
                    access_timestamp: requested_ts.as_u64(),
                    ..Default::default()
                },
            )
            .unwrap();
        assert_eq!(chunk.meta().access_timestamp, requested_ts);

        // Overwrite with a newer primary_ts but older secondary_ts.
        // Result should be component-wise max.
        let ts2 = AccessTimestamp::new(3000, 500);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum,
                    length: data.len() as _,
                    data: data.as_ptr() as u64,
                    access_timestamp: ts2.as_u64(),
                    ..Default::default()
                },
            )
            .unwrap();
        // primary_ts = max(1000, 3000) = 3000
        // secondary_ts = max(2000, 500) = 2000
        assert_eq!(
            chunk.meta().access_timestamp,
            AccessTimestamp::new(3000, 2000)
        );

        // Write with access_timestamp = 0 should use wall-clock time, which
        // is larger than both 3000 and 2000 (current epoch seconds).
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum,
                    length: data.len() as _,
                    data: data.as_ptr() as u64,
                    access_timestamp: 0,
                    ..Default::default()
                },
            )
            .unwrap();
        let ts = chunk.meta().access_timestamp;
        assert!(ts.primary_ts() > 3000);
        assert!(ts.secondary_ts() > 2000);
    }

    /// Test that syncing writes also respect the access_timestamp field.
    #[test]
    fn test_engine_syncing_write_with_access_timestamp() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let chunk_id = b"sync_ts";
        let data = create_aligned_vec(CHUNK_SIZE_SMALL);
        let checksum = crc32c::crc32c(&data);

        // First write to create the chunk.
        let ts1 = AccessTimestamp::new(5000, 6000);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    checksum,
                    length: data.len() as _,
                    data: data.as_ptr() as u64,
                    access_timestamp: ts1.as_u64(),
                    update_ver: 1,
                    ..Default::default()
                },
            )
            .unwrap();
        assert_eq!(chunk.meta().access_timestamp, ts1);

        // Syncing write with a different access_timestamp: component-wise max.
        let ts2 = AccessTimestamp::new(4000, 7000);
        let chunk = engine
            .update(
                chunk_id,
                &mut UpdateReq {
                    is_syncing: true,
                    checksum,
                    length: data.len() as _,
                    data: data.as_ptr() as u64,
                    access_timestamp: ts2.as_u64(),
                    update_ver: 2,
                    ..Default::default()
                },
            )
            .unwrap();
        // primary_ts = max(5000, 4000) = 5000
        // secondary_ts = max(6000, 7000) = 7000
        assert_eq!(
            chunk.meta().access_timestamp,
            AccessTimestamp::new(5000, 7000)
        );
    }

    #[test]
    fn test_set_meta_cache_max_size() {
        let dir = tempfile::tempdir().unwrap();
        let data = create_aligned_vec(CHUNK_SIZE_SMALL);
        let checksum = crc32c::crc32c(&data);

        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            meta_cache_max_size: 1,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let n = 512;
        for i in 0..n {
            engine
                .write(&(i as u64).to_le_bytes(), &data, 0, checksum)
                .unwrap();
        }
        assert!(engine.meta_cache_len() < n);

        engine.set_meta_cache_max_size((n * 2) as u64);

        for i in 0..n {
            engine
                .write(&((i + n) as u64).to_le_bytes(), &data, 0, checksum)
                .unwrap();
        }
        assert!(engine.meta_cache_len() > n);

        assert!(engine.get(&0_u64.to_le_bytes()).unwrap().is_some());
        assert!(engine
            .get(&((2 * n - 1) as u64).to_le_bytes())
            .unwrap()
            .is_some());
    }

    #[test]
    fn test_batch_remove_by_prefix() {
        let prefixes: [[u8; 2]; 4] = [[0x00, 0x00], [0x00, 0x01], [0x01, 0x00], [0x01, 0x01]];
        let chunks_per_prefix = 10u32;

        // Test removing each prefix independently. Each iteration creates a
        // fresh engine with all 4 prefixes, removes one, and verifies the rest.
        for target_idx in 0..prefixes.len() {
            let dir = tempfile::tempdir().unwrap();
            let config = EngineConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();

            // Write chunks: key = prefix ++ index (4 bytes LE).
            for prefix in &prefixes {
                for i in 0..chunks_per_prefix {
                    let mut chunk_id = Vec::from(prefix.as_slice());
                    chunk_id.extend_from_slice(&i.to_le_bytes());
                    engine.write(&chunk_id, &[], 0, 0).unwrap();
                }
            }

            // Verify all 40 chunks exist.
            let total = prefixes.len() as u32 * chunks_per_prefix;
            let all = engine.query_all_chunks(&[]).unwrap();
            assert_eq!(all.len(), total as usize);

            // Remove the target prefix.
            let target_prefix = &prefixes[target_idx];
            let removed = engine
                .batch_remove(target_prefix.as_slice(), u64::MAX)
                .unwrap();
            assert_eq!(removed, chunks_per_prefix as u64);

            // Verify chunks with the target prefix are gone.
            for i in 0..chunks_per_prefix {
                let mut chunk_id = Vec::from(target_prefix.as_slice());
                chunk_id.extend_from_slice(&i.to_le_bytes());
                assert!(
                    engine.get(&chunk_id).unwrap().is_none(),
                    "prefix {:?} chunk {} should have been removed",
                    target_prefix,
                    i
                );
            }

            // Verify all other prefixes still have their chunks intact.
            for (idx, prefix) in prefixes.iter().enumerate() {
                if idx == target_idx {
                    continue;
                }
                for i in 0..chunks_per_prefix {
                    let mut chunk_id = Vec::from(prefix.as_slice());
                    chunk_id.extend_from_slice(&i.to_le_bytes());
                    assert!(
                        engine.get(&chunk_id).unwrap().is_some(),
                        "prefix {:?} chunk {} should still exist (removed prefix {:?})",
                        prefix,
                        i,
                        target_prefix
                    );
                }
            }

            // Verify total count.
            let remaining = engine.query_all_chunks(&[]).unwrap();
            assert_eq!(remaining.len(), (total - chunks_per_prefix) as usize);
        }
    }

    fn persist_uncommitted_update(
        engine: &Engine,
        chunk_id: &[u8],
        data: &[u8],
        offset: u32,
        is_remove: bool,
    ) -> WritingChunk {
        let mut req = UpdateReq {
            offset,
            length: data.len() as _,
            data: data.as_ptr() as _,
            checksum: if is_remove { 0 } else { crc32c::crc32c(data) },
            is_remove,
            ..Default::default()
        };
        let chunk = engine.update_chunk(chunk_id, &mut req).unwrap();
        engine
            .persist_chunks(&[&chunk], true, &mut Default::default())
            .unwrap();
        chunk
    }

    fn assert_chunk_bytes(chunk: &Chunk, expected: &[u8]) {
        assert_eq!(chunk.meta().len as usize, expected.len());
        let mut actual = vec![0u8; expected.len()];
        chunk.pread(&mut actual, 0, false).unwrap();
        assert_eq!(actual, expected);
    }

    fn check_batch_remove_cleans_uncommitted_chunks(reopen_before_remove: bool) {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 2,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let payload = b"committed-payload";
        let overwrite_data = b"aborted-overwrite-payload";
        let append_tail = b"-aborted-tail";
        let new_data = b"uncommitted-new-chunk";
        let sibling_data = b"sibling-uncommitted-chunk";

        let a_committed: &[u8] = b"a:committed";
        let a_new: &[u8] = b"a:new";
        let a_overwrite: &[u8] = b"a:overwrite";
        let a_append: &[u8] = b"a:append";
        let a_pending_rm: &[u8] = b"a:pending_rm";
        let b_committed: &[u8] = b"b:committed";
        let b_new: &[u8] = b"b:new";

        // Committed chunks in target and sibling namespaces.
        for chunk_id in [
            a_committed,
            a_overwrite,
            a_append,
            a_pending_rm,
            b_committed,
        ] {
            engine
                .write(chunk_id, payload, 0, crc32c::crc32c(payload))
                .unwrap();
        }

        // Persisted but uncommitted writes/removes dropped without committing.
        drop(persist_uncommitted_update(
            &engine, a_new, new_data, 0, false,
        ));
        drop(persist_uncommitted_update(
            &engine,
            a_overwrite,
            overwrite_data,
            0,
            false,
        ));
        drop(persist_uncommitted_update(
            &engine,
            a_append,
            append_tail,
            payload.len() as u32,
            false,
        ));
        drop(persist_uncommitted_update(
            &engine,
            a_pending_rm,
            &[],
            0,
            true,
        ));
        drop(persist_uncommitted_update(
            &engine,
            b_new,
            sibling_data,
            0,
            false,
        ));

        let engine = if reopen_before_remove {
            drop(engine);
            Engine::open(&config).unwrap()
        } else {
            engine
        };

        assert_eq!(engine.query_uncommitted_chunks(b"a:").unwrap().len(), 4);
        assert_eq!(engine.batch_remove(b"a:", u64::MAX).unwrap(), 5);
        assert!(!engine.writing_list.contains_key(b"a:".as_slice()));
        assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
        assert!(engine
            .handle_uncommitted_chunks(b"a:", 9)
            .unwrap()
            .is_empty());

        // Reopen and verify no removed uncommitted chunks survive in RocksDB or resurrect.
        drop(engine);
        let engine = Engine::open(&config).unwrap();
        assert!(engine.query_uncommitted_chunks(b"a:").unwrap().is_empty());
        assert!(engine
            .handle_uncommitted_chunks(b"a:", 10)
            .unwrap()
            .is_empty());
        for chunk_id in [a_committed, a_new, a_overwrite, a_append, a_pending_rm] {
            assert!(
                engine.get(chunk_id).unwrap().is_none(),
                "chunk {:?} resurrected after reopen",
                std::str::from_utf8(chunk_id)
            );
        }
        assert!(engine.query_all_chunks(b"a:").unwrap().is_empty());
        assert_eq!(engine.meta_store.query_used_size(b"a:").unwrap(), 0);

        // Sibling namespace must be completely untouched (committed + uncommitted).
        assert_chunk_bytes(&engine.get(b_committed).unwrap().unwrap(), payload);
        let b_uncommitted = engine.query_uncommitted_chunks(b"b:").unwrap();
        assert_eq!(b_uncommitted.len(), 1);
        assert_eq!(b_uncommitted[0].0.as_ref(), b_new);
        engine.handle_uncommitted_chunks(b"b:", 11).unwrap();
        assert_chunk_bytes(&engine.get(b_new).unwrap().unwrap(), sibling_data);
    }

    #[test]
    fn test_batch_remove_cleans_aborted_uncommitted_chunks() {
        check_batch_remove_cleans_uncommitted_chunks(false);
    }

    #[test]
    fn test_batch_remove_cleans_reopened_uncommitted_chunks() {
        check_batch_remove_cleans_uncommitted_chunks(true);
    }

    #[test]
    fn test_batch_remove_rejects_active_inline_write_beyond_limit() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 2,
            ..Default::default()
        })
        .unwrap();
        drop(persist_uncommitted_update(
            &engine, b"p:a", b"first", 0, false,
        ));
        let data = [207u8; 8192];
        let mut req = UpdateReq {
            data: data.as_ptr() as _,
            length: data.len() as _,
            inline_chunk: true,
            without_checksum: true,
            ..Default::default()
        };
        let active = engine.update_chunk(b"p:z", &mut req).unwrap();
        engine
            .persist_chunks(&[&active], true, &mut Default::default())
            .unwrap();

        // The limit bounds selection, but the active-write check covers the whole prefix.
        assert_eq!(
            engine.batch_remove(b"p:", 1),
            Err(Error::InvalidArg(format!(
                "chunk {} is in writing",
                hex::encode_upper(b"p:z")
            )))
        );
        assert_eq!(engine.query_uncommitted_chunks(b"p:").unwrap().len(), 2);
        engine.commit_chunk(active, true).unwrap();
    }

    #[test]
    fn test_batch_remove_counts_overlapping_pending_ids_once() {
        // The committed ID can be inside or outside the first two pending IDs.
        for (committed, remaining) in [(b"p:a", b"p:z"), (b"p:z", b"p:b")] {
            let dir = tempfile::tempdir().unwrap();
            let mut config = EngineConfig {
                path: dir.path().into(),
                create: true,
                prefix_len: 2,
                ..Default::default()
            };
            let engine = Engine::open(&config).unwrap();
            engine
                .write(committed, b"old", 0, crc32c::crc32c(b"old"))
                .unwrap();
            for id in [b"p:z", b"p:b", b"p:a"] {
                drop(persist_uncommitted_update(&engine, id, b"new", 0, false));
            }
            let candidates = engine.collect_aborted_chunk_ids(b"p:", 2).unwrap();
            assert_eq!(candidates.len(), 2);
            assert!(!candidates.contains(b"p:z".as_slice()));
            assert_eq!(engine.batch_remove(b"p:", 2).unwrap(), 2);
            assert!(engine.get(committed).unwrap().is_none());
            let pending = engine.query_uncommitted_chunks(b"p:").unwrap();
            assert_eq!(pending.len(), 1);
            assert_eq!(pending[0].0.as_slice(), remaining);
            assert_eq!(engine.used_size().position_count, 1);
            drop(engine);

            config.create = false;
            let engine = Engine::open(&config).unwrap();
            let recovered = engine.handle_uncommitted_chunks(b"p:", 1).unwrap();
            assert_eq!(recovered.len(), 1);
            assert_eq!(recovered[0].0.as_slice(), remaining);
        }
    }

    #[test]
    fn test_batch_remove_rejects_active_write_and_handles_subprefix_and_pagination() {
        let dir = tempfile::tempdir().unwrap();
        let config = EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        };
        let engine = Engine::open(&config).unwrap();

        let p_committed: &[u8] = b"p/committed";
        let p_active: &[u8] = b"p/active";
        let p_sub_uncommitted: &[u8] = b"p/sub/uncommitted";
        let q_active: &[u8] = b"q/active";
        let data = b"payload";
        let crc = crc32c::crc32c(data);

        engine.write(p_committed, data, 0, crc).unwrap();
        let active_p = persist_uncommitted_update(&engine, p_active, data, 0, false);
        drop(persist_uncommitted_update(
            &engine,
            p_sub_uncommitted,
            data,
            0,
            false,
        ));
        let active_q = persist_uncommitted_update(&engine, q_active, data, 0, false);

        // Active in-flight write in target prefix must be rejected without mutating state.
        assert!(matches!(
            engine.batch_remove(b"p", u64::MAX),
            Err(Error::InvalidArg(_))
        ));
        assert!(engine.get(p_committed).unwrap().is_some());

        // max_count == 0 is a no-op.
        assert_eq!(engine.batch_remove(b"p", 0).unwrap(), 0);

        // Sub-prefix removal does not collide with active write outside that sub-prefix.
        assert_eq!(engine.batch_remove(b"p/sub/", u64::MAX).unwrap(), 1);
        assert!(engine.get(p_committed).unwrap().is_some());

        // Abort active_p while keeping active_q alive in sibling namespace.
        drop(active_p);

        // Paginated removal with max_count == 1 removes committed then uncommitted-only chunk.
        assert_eq!(engine.batch_remove(b"p", 1).unwrap(), 1);
        assert_eq!(engine.batch_remove(b"p", 1).unwrap(), 1);
        assert_eq!(engine.batch_remove(b"p", 1).unwrap(), 0);
        assert!(engine.query_all_chunks(b"p").unwrap().is_empty());
        assert!(engine.query_uncommitted_chunks(b"p").unwrap().is_empty());

        // Sibling active write must still commit cleanly.
        let committed_q = engine.commit_chunk(active_q, true).unwrap();
        assert_chunk_bytes(&committed_q, data);
        drop(committed_q);

        // Empty prefix (shorter than prefix_len) cleans committed + uncommitted across all namespaces.
        drop(persist_uncommitted_update(
            &engine,
            b"r/uncommitted",
            data,
            0,
            false,
        ));
        assert_eq!(engine.batch_remove([], u64::MAX).unwrap(), 2);
        assert!(engine.query_uncommitted_chunks(b"r").unwrap().is_empty());
        assert!(engine.query_all_chunks(b"q").unwrap().is_empty());
        assert_eq!(engine.used_size().position_count, 0);
        assert_eq!(engine.used_size().position_rc, 0);
    }
}
