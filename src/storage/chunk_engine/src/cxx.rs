use std::collections::BTreeMap;
use std::mem::ManuallyDrop;
use std::ops::Not;
use std::path::PathBuf;
use std::pin::Pin;
use std::sync::{Arc, Weak};

use crate::*;
pub use ::cxx::{CxxString, CxxVector};

impl ffi::UpdateReq {
    pub(crate) fn uses_64kib_extents(&self) -> bool {
        self.use_64kib_extents && !self.exact_chunk_size
    }
}

fn create(
    path: &str,
    option: &ffi::EngineOption,
    out_error_kind: &mut u8,
    error: Pin<&mut CxxString>,
) -> *mut Engine {
    *out_error_kind = ErrorKind::Other as u8;
    let stats_level = match StatsLevel::try_from(option.stats_level) {
        Ok(level) => level,
        Err(e) => {
            *out_error_kind = e.kind() as u8;
            error.push_str(&e.to_string());
            return std::ptr::null_mut();
        }
    };
    let config = EngineConfig {
        path: PathBuf::from(path),
        create: option.create,
        prefix_len: option.prefix_len as usize,
        use_direct_io_for_wal: option.use_direct_io_for_wal,
        use_direct_reads: option.use_direct_reads,
        max_background_jobs: option.max_background_jobs,
        block_cache_size: option.block_cache_size,
        meta_cache_max_size: option.meta_cache_max_size as usize,
        meta_rocksdb_path: option
            .meta_rocksdb_path
            .is_empty()
            .not()
            .then(|| PathBuf::from(&option.meta_rocksdb_path)),
        stats_level,
    };
    match Engine::open(&config) {
        Ok(engine) => Box::into_raw(Box::new(engine)),
        Err(e) => {
            *out_error_kind = e.kind() as u8;
            error.push_str(&e.to_string());
            std::ptr::null_mut()
        }
    }
}

fn release(_engine: Box<Engine>) {}

fn merge_query_raw_chunks(
    sources: &[ffi::MergeQuerySource<'_>],
    begin: &[u8],
    end: &[u8],
    max_count: u64,
    mut error: Pin<&mut CxxString>,
) -> Box<RawChunks> {
    error.as_mut().clear();
    let sources: Vec<_> = sources
        .iter()
        .map(|source| (source.engine, source.prefix))
        .collect();
    match Engine::merge_query_chunks(&sources, begin, end, max_count) {
        Ok(vec) => Box::new(RawChunks { vec }),
        Err(e) => {
            error.push_str(&e.to_string());
            Box::default()
        }
    }
}

#[allow(dead_code)]
struct LogGuard(tracing_appender::non_blocking::WorkerGuard);

fn init_log(path: &str, error: Pin<&mut CxxString>) -> *mut LogGuard {
    match rolling_file::BasicRollingFileAppender::new(
        path,
        rolling_file::RollingConditionBasic::new().max_size(Size::mebibyte(500).into()),
        20,
    ) {
        Ok(file_appender) => {
            let (non_blocking, guard) = tracing_appender::non_blocking(file_appender);
            tracing_subscriber::fmt()
                .with_max_level(tracing::Level::INFO)
                .with_writer(non_blocking)
                .with_ansi(false)
                .init();
            Box::into_raw(Box::new(LogGuard(guard)))
        }
        Err(e) => {
            error.push_str(&e.to_string());
            std::ptr::null_mut()
        }
    }
}

/// The allocation identity of one read handle, held without pinning its disk extents.
pub struct WeakChunk(Weak<Chunk>);

impl WeakChunk {
    /// Compare with a chunk held alive by the current read.
    pub fn matches(&self, current: &Chunk) -> bool {
        // The weak reference keeps the Arc allocation address reserved even after
        // its Chunk has been dropped. Comparing addresses never dereferences it.
        std::ptr::eq(self.0.as_ptr(), current)
    }

    /// True once the last strong owner of this particular Chunk has gone away.
    pub fn expired(&self) -> bool {
        self.0.strong_count() == 0
    }
}

impl Chunk {
    fn raw_meta(&self) -> &ffi::RawMeta {
        unsafe { std::mem::transmute(self.meta()) }
    }

    fn raw_etag(&self) -> &[u8] {
        &self.meta().etag
    }

    fn uncommitted(&self) -> bool {
        self.meta().uncommitted
    }

    fn raw_inline_data(&self) -> &[u8] {
        if let Some(data) = &self.meta().inline_data {
            data
        } else {
            &[]
        }
    }

    fn raw_fragment_checksums(&self) -> &[u32] {
        &self.meta().fragment_checksums
    }

    /// Return the raw u64 representation of the chunk's access_timestamp.
    fn raw_access_timestamp(&self) -> u64 {
        self.meta().access_timestamp.as_u64()
    }

    /// Return the access_count of the chunk.
    fn raw_access_count(&self) -> u32 {
        self.meta().access_count
    }
}

impl WritingChunk {
    fn raw_meta(&self) -> &ffi::RawMeta {
        self.chunk.raw_meta()
    }

    fn raw_etag(&self) -> &[u8] {
        self.chunk.raw_etag()
    }

    fn uncommitted(&self) -> bool {
        self.chunk.uncommitted()
    }

    fn raw_inline_data(&self) -> &[u8] {
        self.chunk.raw_inline_data()
    }

    fn raw_fragment_checksums(&self) -> &[u32] {
        self.chunk.raw_fragment_checksums()
    }

    fn raw_access_timestamp(&self) -> u64 {
        self.chunk.raw_access_timestamp()
    }

    fn raw_access_count(&self) -> u32 {
        self.chunk.raw_access_count()
    }

    fn raw_chunk(&self) -> *const Chunk {
        &self.chunk
    }

    fn raw_is_remove(&self) -> bool {
        self.is_remove
    }

    fn set_chain_ver(&mut self, chain_ver: u32) {
        self.chunk.set_chain_ver(chain_ver);
    }
}

impl Engine {
    fn raw_used_size(&self) -> ffi::RawUsedSize {
        unsafe { std::mem::transmute(self.used_size()) }
    }

    fn raw_meta_cache_len(&self) -> u64 {
        self.meta_cache_len() as u64
    }

    fn take_raw_rocksdb_db_get_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_rocksdb_db_get_count_micros()
    }

    fn take_raw_rocksdb_db_seek_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_rocksdb_db_seek_count_micros()
    }

    fn take_raw_rocksdb_block_cache_hit_count(&self) -> u64 {
        self.take_rocksdb_block_cache_hit_count()
    }

    fn take_raw_rocksdb_block_cache_miss_count(&self) -> u64 {
        self.take_rocksdb_block_cache_miss_count()
    }

    fn take_raw_rocksdb_db_write_bytes(&self) -> u64 {
        self.take_rocksdb_db_write_bytes()
    }

    fn take_raw_rocksdb_db_write_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_rocksdb_db_write_count_micros()
    }

    fn take_raw_rocksdb_wal_sync_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_rocksdb_wal_sync_count_micros()
    }

    fn raw_rocksdb_immutable_memtable_count(&self) -> u64 {
        self.rocksdb_immutable_memtable_count()
    }

    fn take_raw_rocksdb_flush_write_bytes(&self) -> u64 {
        self.take_rocksdb_flush_write_bytes()
    }

    fn raw_rocksdb_level0_file_count(&self) -> u64 {
        self.rocksdb_level0_file_count()
    }

    fn take_raw_rocksdb_compaction_write_bytes(&self) -> u64 {
        self.take_rocksdb_compaction_write_bytes()
    }

    fn take_raw_rocksdb_stall_micros(&self) -> u64 {
        self.take_rocksdb_stall_micros()
    }

    fn set_rocksdb_stats_level_cxx(
        &self,
        rocksdb_stats_level: u8,
        error: Pin<&mut CxxString>,
    ) -> bool {
        match StatsLevel::try_from(rocksdb_stats_level) {
            Ok(level) => {
                self.set_rocksdb_stats_level(level);
                error.clear();
                true
            }
            Err(e) => {
                error.push_str(&e.to_string());
                false
            }
        }
    }

    fn get_raw_chunk(&self, chunk_id: &[u8], error: Pin<&mut CxxString>) -> *const Chunk {
        match self.get(chunk_id) {
            Ok(None) => {
                error.clear();
                std::ptr::null()
            }
            Ok(Some(c)) => {
                error.clear();
                Arc::into_raw(c)
            }
            Err(e) => {
                error.push_str(&e.to_string());
                std::ptr::null()
            }
        }
    }

    fn get_raw_chunks(
        &self,
        reqs: &mut [GetReq],
        allow_uncommitted: bool,
        error: Pin<&mut CxxString>,
    ) -> bool {
        let mut chunk_map = reqs
            .iter()
            .map(|r| {
                let opt = GetOption {
                    update_primary_ts: r.update_primary_ts,
                    update_secondary_ts: r.update_secondary_ts,
                };
                (r.chunk_id, (opt, None))
            })
            .collect::<BTreeMap<_, (GetOption, Option<ChunkArc>)>>();
        let waited = match self.batch_get(&mut chunk_map, allow_uncommitted) {
            Ok(waited) => waited,
            Err(e) => {
                error.push_str(&e.to_string());
                return false;
            }
        };

        for req in reqs {
            match chunk_map.get(req.chunk_id) {
                Some((_, Some(c))) => req.chunk_ptr = Arc::into_raw(c.clone()),
                _ => req.chunk_ptr = std::ptr::null_mut(),
            }
        }
        error.clear();
        waited
    }

    /// Snapshot the strong-reference count of the Rust `Arc<Chunk>`, or zero
    /// for null. This does not change the count, read metadata, or lock the
    /// allocator. Other threads may change the count immediately after it is read.
    /// Counts this Arc's owners, including the caller, not all references to
    /// the chunk ID or physical position.
    ///
    /// # Safety
    /// A non-null pointer must come from `Arc::into_raw`, as used by
    /// `get_raw_chunk` and `get_raw_chunks`. The caller must retain its owning
    /// strong reference for the whole call. In particular, do not pass the
    /// borrowed pointer returned by `WritingChunk::raw_chunk`.
    pub unsafe fn raw_chunk_strong_count(&self, chunk: *const Chunk) -> usize {
        if chunk.is_null() {
            return 0;
        }
        // Borrow the caller's raw Arc without adding or releasing a reference.
        let chunk = ManuallyDrop::new(unsafe { Arc::from_raw(chunk) });
        Arc::strong_count(&chunk)
    }

    /// Create a weak identity handle. A null pointer yields an expired handle.
    ///
    /// # Safety
    /// A non-null pointer must be an owned raw Arc from `get_raw_chunk` or
    /// `get_raw_chunks`, held alive by the caller throughout this call.
    /// `WritingChunk::raw_chunk` returns a borrowed pointer and is ineligible.
    pub unsafe fn downgrade_raw_chunk(&self, chunk: *const Chunk) -> Box<WeakChunk> {
        if chunk.is_null() {
            return Box::new(WeakChunk(Weak::new()));
        }
        // Leave ownership of the raw strong reference with the caller.
        let chunk = ManuallyDrop::new(unsafe { Arc::from_raw(chunk) });
        Box::new(WeakChunk(Arc::downgrade(&chunk)))
    }

    unsafe fn release_raw_chunk(&self, chunk: *const Chunk) {
        if !chunk.is_null() {
            Arc::from_raw(chunk);
        }
    }

    unsafe fn release_writing_chunk(&self, chunk: *mut WritingChunk) {
        if !chunk.is_null() {
            let _ = Box::from_raw(chunk);
        }
    }

    fn update_raw_chunk(
        &self,
        chunk_id: &[u8],
        mut req: Pin<&mut ffi::UpdateReq>,
        error: Pin<&mut CxxString>,
    ) -> *mut WritingChunk {
        match self.update_chunk(chunk_id, &mut req) {
            Ok(chunk) => Box::into_raw(Box::new(chunk)),
            Err(e) => {
                error.push_str(&e.to_string());
                req.out_error_code = match e {
                    Error::IoError(_) => 4011,                      // ChunkWriteFailed
                    Error::RocksDBError(_) => 4003,                 // ChunkMetadataSetError
                    Error::MetaError(_) => 4002,                    // ChunkMetadataGetError
                    Error::InvalidArg(_) => 3,                      // InvalidArg
                    Error::Interrupted(_) => 999,                   // Interrupted
                    Error::SerializationError(_) => 4002,           // ChunkMetadataGetError
                    Error::ChecksumMismatch(_) => 4080,             // ChecksumMismatch
                    Error::ChunkAccessTimestampMismatch(_) => 4093, // ChunkAccessTimestampMismatch
                    Error::ChainVersionMismatch(_) => 4081,         // ChainVersionMismatch
                    Error::ChunkETagMismatch(_) => 4083,            // ChunkETagMismatch
                    Error::ChunkAlreadyExists => 4084,              // ChunkAlreadyExists
                    Error::ChunkCommittedUpdate(_) => 4008,         // ChunkCommittedUpdate
                    Error::ChunkMissingUpdate(_) => 4007,           // ChunkMissingUpdate
                    Error::NoSpace => 7021,                         // NoSpace
                };
                std::ptr::null_mut()
            }
        }
    }

    fn persist_raw_chunks(
        &self,
        chunks: &[*const WritingChunk],
        sync: bool,
        metrics: Pin<&mut RocksDBMetrics>,
        error: Pin<&mut CxxString>,
    ) {
        match self.persist_chunks(
            unsafe { std::mem::transmute::<&[*const WritingChunk], &[&WritingChunk]>(chunks) },
            sync,
            metrics.get_mut(),
        ) {
            Ok(_) => (),
            Err(e) => error.push_str(&e.to_string()),
        }
    }

    unsafe fn commit_raw_chunk(
        &self,
        new_chunk: *mut WritingChunk,
        sync: bool,
        error: Pin<&mut CxxString>,
    ) {
        let new_chunk = Box::from_raw(new_chunk);
        match self.commit_chunk(*new_chunk, sync) {
            Ok(_) => (),
            Err(e) => error.push_str(&e.to_string()),
        }
    }

    unsafe fn discard_raw_chunks(&self, chunks: &[*mut WritingChunk], error: Pin<&mut CxxString>) {
        let chunks = chunks.iter().map(|c| *Box::from_raw(*c)).collect();
        if let Err(e) = self.discard_chunks(chunks) {
            error.push_str(&e.to_string());
        }
    }

    unsafe fn commit_raw_chunks(
        &self,
        reqs: &[*mut WritingChunk],
        sync: bool,
        metrics: Pin<&mut RocksDBMetrics>,
        error: Pin<&mut CxxString>,
    ) {
        let chunks = reqs.iter().map(|c| *Box::from_raw(*c)).collect::<Vec<_>>();
        match self.commit_chunks(chunks, sync, metrics.get_mut()) {
            Ok(_) => (),
            Err(e) => error.push_str(&e.to_string()),
        }
    }

    unsafe fn persist_and_commit_raw_chunks(
        &self,
        persist_chunks: &[*const WritingChunk],
        commit_reqs: &[*mut WritingChunk],
        sync: bool,
        metrics: Pin<&mut RocksDBMetrics>,
        error: Pin<&mut CxxString>,
    ) {
        let commit_chunks = commit_reqs
            .iter()
            .map(|c| *Box::from_raw(*c))
            .collect::<Vec<_>>();
        match self.persist_and_commit_chunks(
            unsafe {
                std::mem::transmute::<&[*const WritingChunk], &[&WritingChunk]>(persist_chunks)
            },
            commit_chunks,
            sync,
            metrics.get_mut(),
        ) {
            Ok(_) => (),
            Err(e) => error.push_str(&e.to_string()),
        }
    }

    fn query_raw_chunks(
        &self,
        begin: &[u8],
        end: &[u8],
        max_count: u64,
        error: Pin<&mut CxxString>,
    ) -> Box<RawChunks> {
        match self.query_chunks(begin, end, max_count) {
            Ok(vec) => Box::new(RawChunks { vec }),
            Err(e) => {
                error.push_str(&e.to_string());
                Default::default()
            }
        }
    }

    fn query_all_raw_chunks(&self, prefix: &[u8], error: Pin<&mut CxxString>) -> Box<RawChunks> {
        match self.query_all_chunks(prefix) {
            Ok(vec) => Box::new(RawChunks { vec }),
            Err(e) => {
                error.push_str(&e.to_string());
                Default::default()
            }
        }
    }

    fn query_raw_chunk_metadata_page(
        &self,
        prefix: &[u8],
        begin: &[u8],
        max_count: u32,
        invalid_arg: &mut bool,
        mut error: Pin<&mut CxxString>,
    ) -> Box<RawChunks> {
        error.as_mut().clear();
        *invalid_arg = false;
        match self.query_chunk_metadata_page(prefix, begin, max_count) {
            Ok(vec) => Box::new(RawChunks { vec }),
            Err(e) => {
                *invalid_arg = matches!(e, Error::InvalidArg(_));
                error.push_str(&e.to_string());
                Default::default()
            }
        }
    }

    fn query_raw_sync_chunk_page(
        &self,
        prefix: &[u8],
        begin: &ffi::RawSyncChunkBoundary,
        upper_bound: &ffi::RawSyncChunkBoundary,
        max_committed: u64,
        mut error: Pin<&mut CxxString>,
    ) -> Box<RawSyncChunkPage> {
        error.as_mut().clear();
        let result = (|| {
            let begin = SyncChunkBoundary::try_from(begin)?;
            let upper_bound = SyncChunkBoundary::try_from(upper_bound)?;
            self.query_sync_chunk_page(prefix, &begin, &upper_bound, max_committed)
        })();
        match result {
            Ok(page) => Box::new(RawSyncChunkPage(page)),
            Err(e) => {
                error.push_str(&e.to_string());
                // An error must never resemble a successful terminal page.
                Box::new(RawSyncChunkPage(SyncChunkPage {
                    entries: Vec::new(),
                    covered_end: SyncChunkBoundary::Start,
                    reached_upper_bound: false,
                }))
            }
        }
    }

    fn query_raw_chunks_by_timestamp(
        &self,
        prefix: &[u8],
        begin: u64,
        end: u64,
        last_chunk_id: &[u8],
        max_count: u64,
        error: Pin<&mut CxxString>,
    ) -> Box<RawChunks> {
        match self.query_chunks_by_timestamp(
            prefix,
            begin,
            end,
            last_chunk_id.is_empty().not().then_some(last_chunk_id),
            max_count,
        ) {
            Ok(vec) => Box::new(RawChunks { vec }),
            Err(e) => {
                error.push_str(&e.to_string());
                Default::default()
            }
        }
    }

    fn batch_query_raw_chunks(
        &self,
        ranges: &[ffi::BatchQueryRange],
        error: Pin<&mut CxxString>,
    ) -> Box<RawBatchChunks> {
        let rust_ranges = ranges.iter().map(|r| (r.begin, r.end, r.max_count));
        match self.batch_query_chunks(rust_ranges) {
            Ok(results) => Box::new(RawBatchChunks { chunks: results }),
            Err(e) => {
                error.push_str(&e.to_string());
                Box::default()
            }
        }
    }

    fn raw_batch_remove(&self, prefix: &[u8], max_count: u64, error: Pin<&mut CxxString>) -> u64 {
        match self.batch_remove(prefix, max_count) {
            Ok(cnt) => cnt,
            Err(e) => {
                error.push_str(&e.to_string());
                0
            }
        }
    }

    fn query_raw_used_size(&self, prefix: &[u8], error: Pin<&mut CxxString>) -> u64 {
        match self.meta_store.query_used_size(prefix) {
            Ok(size) => size,
            Err(e) => {
                error.push_str(&e.to_string());
                0
            }
        }
    }

    fn query_uncommitted_raw_chunks(
        &self,
        prefix: &[u8],
        error: Pin<&mut CxxString>,
    ) -> Box<RawChunks> {
        match self.query_uncommitted_chunks(prefix) {
            Ok(chunks) => Box::new(RawChunks { vec: chunks }),
            Err(e) => {
                error.push_str(&e.to_string());
                Default::default()
            }
        }
    }

    fn handle_uncommitted_raw_chunks(
        &self,
        prefix: &[u8],
        chain_ver: u32,
        error: Pin<&mut CxxString>,
    ) -> Box<RawChunks> {
        match self.handle_uncommitted_chunks(prefix, chain_ver) {
            Ok(chunks) => Box::new(RawChunks { vec: chunks }),
            Err(e) => {
                error.push_str(&e.to_string());
                Box::default()
            }
        }
    }

    fn raw_pending_request(&self, chunk_id: &[u8], request: &mut ffi::RawPendingRequest) -> bool {
        let Some(pending) = self.pending_request(chunk_id) else {
            return false;
        };
        *request = ffi::RawPendingRequest {
            client_low: pending.client_low,
            client_high: pending.client_high,
            request_id: pending.request_id,
        };
        true
    }

    fn query_pending_raw_batch(&self, chunk_id: &[u8]) -> Box<RawChunks> {
        Box::new(RawChunks {
            vec: self.pending_batch(chunk_id),
        })
    }

    fn reopen_pending_raw_chunk(
        &self,
        chunk_id: &[u8],
        error: Pin<&mut CxxString>,
    ) -> *mut WritingChunk {
        match self.reopen_pending_chunk(chunk_id) {
            Ok(Some(chunk)) => Box::into_raw(Box::new(chunk)),
            Ok(None) => std::ptr::null_mut(),
            Err(e) => {
                error.push_str(&e.to_string());
                std::ptr::null_mut()
            }
        }
    }

    fn discard_uncommitted_raw_chunks(&self, prefix: &[u8], mut error: Pin<&mut CxxString>) -> u64 {
        error.as_mut().clear();
        match self.discard_uncommitted_chunks(prefix) {
            Ok(count) => count,
            Err(e) => {
                error.push_str(&e.to_string());
                0
            }
        }
    }

    fn raw_count_chunk_sizes(
        &self,
        mut chunk_size_list: Pin<&mut CxxVector<u64>>,
        mut used_size_list: Pin<&mut CxxVector<ffi::RawUsedSize>>,
    ) {
        for (size, used_size) in self.count_chunk_sizes() {
            chunk_size_list.as_mut().push(size.0);
            used_size_list
                .as_mut()
                .push(unsafe { std::mem::transmute::<UsedSize, ffi::RawUsedSize>(used_size) });
        }
    }

    fn raw_start_backfill_worker(&self) {
        self.start_backfill_worker();
    }

    fn raw_stop_backfill_worker(&self) {
        self.stop_backfill_worker();
    }

    fn raw_query_backfill_status(&self) -> Box<RawBackfillStatus> {
        Box::new(RawBackfillStatus(self.query_backfill_status()))
    }

    fn raw_sync_and_clear_dirty_chunks(
        &self,
        out_error_kind: &mut u8,
        error: Pin<&mut CxxString>,
    ) -> u64 {
        *out_error_kind = ErrorKind::Other as u8;
        match self.sync_and_clear_dirty_chunks() {
            Ok(count) => count,
            Err(e) => {
                *out_error_kind = e.kind() as u8;
                error.push_str(&e.to_string());
                0
            }
        }
    }

    fn raw_check_dirty_chunks_on_load(
        &self,
        force_verify: bool,
        out_error_kind: &mut u8,
        error: Pin<&mut CxxString>,
    ) -> bool {
        *out_error_kind = ErrorKind::Other as u8;
        match self.check_dirty_chunks_on_load(force_verify) {
            Ok(()) => true,
            Err(e) => {
                *out_error_kind = e.kind() as u8;
                error.push_str(&e.to_string());
                false
            }
        }
    }

    fn raw_count_dirty_chunks(&self, error: Pin<&mut CxxString>) -> u64 {
        match self.count_dirty_chunks() {
            Ok(count) => count,
            Err(e) => {
                error.push_str(&e.to_string());
                0
            }
        }
    }
}

#[derive(Default)]
struct RawChunks {
    vec: Vec<(Bytes, ChunkMeta)>,
}

#[derive(Default)]
struct RawBatchChunks {
    chunks: Vec<Vec<(Bytes, ChunkMeta)>>, // Store results directly without flattening
}

struct RawSyncChunkPage(SyncChunkPage);

impl TryFrom<&ffi::RawSyncChunkBoundary> for SyncChunkBoundary {
    type Error = Error;

    fn try_from(boundary: &ffi::RawSyncChunkBoundary) -> Result<Self> {
        use ffi::RawSyncChunkBoundaryKind as Kind;
        match boundary.kind {
            Kind::ChunkId => Ok(Self::ChunkId(boundary.chunk_id.as_slice().into())),
            Kind::Start | Kind::End if !boundary.chunk_id.is_empty() => Err(Error::InvalidArg(
                "sync page Start/End boundaries must have an empty chunk_id".into(),
            )),
            Kind::Start => Ok(Self::Start),
            Kind::End => Ok(Self::End),
            _ => Err(Error::InvalidArg(format!(
                "unknown sync page boundary kind: {}",
                boundary.kind.repr
            ))),
        }
    }
}

impl From<&SyncChunkBoundary> for ffi::RawSyncChunkBoundary {
    fn from(boundary: &SyncChunkBoundary) -> Self {
        use ffi::RawSyncChunkBoundaryKind as Kind;
        let (kind, chunk_id) = match boundary {
            SyncChunkBoundary::Start => (Kind::Start, Vec::new()),
            SyncChunkBoundary::ChunkId(chunk_id) => (Kind::ChunkId, chunk_id.to_vec()),
            SyncChunkBoundary::End => (Kind::End, Vec::new()),
        };
        Self { kind, chunk_id }
    }
}

impl RawSyncChunkPage {
    fn len(&self) -> usize {
        self.0.entries.len()
    }

    fn chunk_id(&self, pos: usize) -> &[u8] {
        self.0.entries[pos].0.as_ref()
    }

    fn chunk_meta(&self, pos: usize) -> ffi::RawSyncChunkMeta {
        let meta = &self.0.entries[pos].1;
        ffi::RawSyncChunkMeta {
            chain_ver: meta.chain_ver,
            chunk_ver: meta.chunk_ver,
            checksum: meta.checksum,
            uncommitted: meta.uncommitted,
        }
    }

    fn covered_end(&self) -> ffi::RawSyncChunkBoundary {
        (&self.0.covered_end).into()
    }

    fn reached_upper_bound(&self) -> bool {
        self.0.reached_upper_bound
    }
}

impl RawChunks {
    fn len(&self) -> usize {
        self.vec.len()
    }

    fn chunk_id(&self, pos: usize) -> &[u8] {
        self.vec[pos].0.as_ref()
    }

    fn chunk_meta(&self, pos: usize) -> &ffi::RawMeta {
        unsafe { std::mem::transmute(&self.vec[pos].1) }
    }

    fn chunk_capacity(&self, pos: usize) -> u32 {
        self.vec[pos].1.capacity()
    }

    fn chunk_etag(&self, pos: usize) -> &[u8] {
        &self.vec[pos].1.etag
    }

    fn chunk_uncommitted(&self, pos: usize) -> bool {
        self.vec[pos].1.uncommitted
    }

    fn chunk_inline_data(&self, pos: usize) -> &[u8] {
        if let Some(data) = &self.vec[pos].1.inline_data {
            data
        } else {
            &[]
        }
    }

    fn chunk_fragment_checksums(&self, pos: usize) -> &[u32] {
        &self.vec[pos].1.fragment_checksums
    }

    fn chunk_access_timestamp(&self, pos: usize) -> u64 {
        self.vec[pos].1.access_timestamp.as_u64()
    }

    fn chunk_access_count(&self, pos: usize) -> u32 {
        self.vec[pos].1.access_count
    }
}

impl RawBatchChunks {
    fn range_count(&self) -> usize {
        self.chunks.len()
    }

    fn range_len(&self, range_idx: usize) -> usize {
        self.chunks[range_idx].len()
    }

    fn total_chunk_count(&self) -> usize {
        self.chunks.iter().map(|range| range.len()).sum()
    }

    fn chunk_id(&self, range_idx: usize, pos: usize) -> &[u8] {
        self.chunks[range_idx][pos].0.as_ref()
    }

    fn chunk_meta(&self, range_idx: usize, pos: usize) -> &ffi::RawMeta {
        unsafe { std::mem::transmute(&self.chunks[range_idx][pos].1) }
    }

    fn chunk_capacity(&self, range_idx: usize, pos: usize) -> u32 {
        self.chunks[range_idx][pos].1.capacity()
    }

    fn chunk_etag(&self, range_idx: usize, pos: usize) -> &[u8] {
        &self.chunks[range_idx][pos].1.etag
    }

    fn chunk_uncommitted(&self, range_idx: usize, pos: usize) -> bool {
        self.chunks[range_idx][pos].1.uncommitted
    }

    fn chunk_inline_data(&self, range_idx: usize, pos: usize) -> &[u8] {
        if let Some(data) = &self.chunks[range_idx][pos].1.inline_data {
            data
        } else {
            &[]
        }
    }

    fn chunk_fragment_checksums(&self, range_idx: usize, pos: usize) -> &[u32] {
        &self.chunks[range_idx][pos].1.fragment_checksums
    }

    fn chunk_access_timestamp(&self, range_idx: usize, pos: usize) -> u64 {
        self.chunks[range_idx][pos].1.access_timestamp.as_u64()
    }

    fn chunk_access_count(&self, range_idx: usize, pos: usize) -> u32 {
        self.chunks[range_idx][pos].1.access_count
    }
}

struct RawBackfillStatus(BackfillStatus);

impl RawBackfillStatus {
    fn is_running(&self) -> bool {
        self.0.is_running
    }

    fn remaining(&self) -> u64 {
        self.0.remaining
    }

    fn processed(&self) -> u64 {
        self.0.processed
    }

    fn skipped(&self) -> u64 {
        self.0.skipped
    }

    fn has_error(&self) -> bool {
        self.0.error.is_some()
    }

    fn error(&self) -> &str {
        self.0.error.as_deref().unwrap_or("")
    }
}

// CXX derives Clone by cloning every field, including Copy fields in structs
// that also own strings or vectors. Limit this allowance to generated bridge code.
#[allow(clippy::clone_on_copy)]
#[::cxx::bridge(namespace = "hf3fs::chunk_engine")]
pub mod ffi {
    #[derive(Default, Clone, PartialEq, Eq, Debug)]
    struct EngineOption {
        create: bool,
        prefix_len: u64,
        use_direct_io_for_wal: bool,
        use_direct_reads: bool,
        max_background_jobs: u32,
        /// Size of the RocksDB block cache in bytes. 0 means no custom block cache.
        block_cache_size: u64,
        /// Maximum number of entries in the metadata cache (LRU). 0 means use the default.
        meta_cache_max_size: u64,
        /// Optional standalone path for the chunk meta RocksDB.
        /// Empty string (default) keeps the legacy layout: `{path}/meta`.
        meta_rocksdb_path: String,
        /// RocksDB `StatsLevel` in C++ enum numbering: 0 `kDisableAll`, 2
        /// `kExceptTimers`, 3 `kExceptDetailedTimers`, 4 `kExceptTimeForMutex`, 5 `kAll`.
        /// 1 (`kExceptHistogramOrTimers`) is rejected because the Rust binding has no
        /// level numbered 1: it numbers its levels one higher from there and passes the
        /// number to C unchanged. A field left unset is 0, which turns statistics off, so
        /// set it explicitly.
        stats_level: u8,
    }

    /// A timer histogram's operation count and summed microseconds since the previous sample.
    ///
    /// RocksDB records timer histograms only at `kExceptDetailedTimers` and above, so a DB
    /// opened below that reports an empty histogram.
    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    struct RocksDBHistogramCountMicros {
        count: u64,
        total_us: u64,
    }

    #[derive(Default, Clone, PartialEq, Eq, Debug)]
    struct UpdateReq {
        is_truncate: bool,
        is_extend: bool,
        is_remove: bool,
        is_syncing: bool,
        inline_chunk: bool,
        fail_if_exists: bool,
        without_checksum: bool,
        use_normal_fd: bool,
        /// Use exact size-class allocation (4KiB-aligned) instead of power-of-two rounding.
        /// This minimizes wasted space when the data size is a fixed, known value.
        exact_chunk_size: bool,
        /// Disable allocation of additional extents when an append outgrows capacity.
        /// Growth uses contiguous CoW; existing extents and in-capacity appends remain valid.
        /// Defaults to false so Rust callers retain multi-extent append behavior.
        disable_append_optimization: bool,
        /// When true, this is a PUT (replace) operation: the chunk data and length are entirely
        /// determined by the current write. The old chunk content is NOT read or merged —
        /// the new data fully replaces any previous content.
        is_put: bool,
        /// When true and `expected_tag` is non-empty, a non-existent chunk bypasses the ETag
        /// check and the write proceeds as a creation. If the chunk exists, the normal
        /// `expected_tag` comparison is still enforced.
        tag_match_or_create: bool,
        update_ver: u32,
        chain_ver: u32,
        checksum: u32,
        length: u32,
        offset: u32,
        data: u64,
        last_request_id: u64,
        last_client_low: u64,
        last_client_high: u64,
        expected_tag: &'static [u8],
        desired_tag: &'static [u8],
        // When non-zero, requires that both components of the chunk's access_timestamp are
        // no greater than the corresponding components of this value, i.e.
        // meta.primary_ts <= max_access_timestamp.primary_ts AND
        // meta.secondary_ts <= max_access_timestamp.secondary_ts.
        // This allows updates to proceed even when replicas have slightly different
        // access_timestamps, as long as they all fall within the given bound.
        max_access_timestamp: u64,
        // When non-zero, override the chunk's access_timestamp with this value instead
        // of using the current wall-clock time.  If the chunk already exists, the
        // resulting access_timestamp is the component-wise maximum of the old timestamp
        // and this value (i.e. each of primary_ts and secondary_ts is independently
        // maximised).  This also applies when is_syncing is true.
        access_timestamp: u64,
        /// Use 64 KiB extents for new disk layouts and append allocations.
        /// Overwrites reuse unchanged 64 KiB extents. Defaults to false.
        /// Applies when `exact_chunk_size` is false and overrides `disable_append_optimization`.
        use_64kib_extents: bool,

        out_non_existent: bool,
        out_error_code: u16,
        // Machine-readable details for Error::ChecksumMismatch.  Source values
        // are defined by ChecksumMismatchSource in utils/result.rs.
        out_checksum_mismatch_source: u8,
        out_checksum_mismatch_expected: u32,
        out_checksum_mismatch_actual: u32,
        // Machine-readable origin for Error::IoError during update. Source
        // values are defined by UpdateIoErrorSource in utils/result.rs.
        out_io_error_source: u8,
        out_commit_ver: u32,
        out_chain_ver: u32,
        out_checksum: u32,
        out_etag: Vec<u8>, // returns the original etag when chunk etag mismatch.

        // metrics.
        copy_on_write_times: u64,
        copy_on_write_latency: u64,
        copy_on_write_read_bytes: u64,
        copy_on_write_read_times: u64,
        copy_on_write_read_latency: u64,

        checksum_reuse: u64,
        checksum_combine: u64,
        checksum_recalculate: u64,

        safe_write_direct_append: u64,
        safe_write_indirect_append: u64,
        /// Retained for compatibility; shrinking truncates now use copy-on-write.
        safe_write_truncate_shorten: u64,
        safe_write_truncate_extend: u64,
        safe_write_read_tail_times: u64,
        safe_write_read_tail_bytes: u64,

        meta_lock_times: u64,
        meta_lock_latency: u64,
        meta_lookup_times: u64,
        meta_lookup_latency: u64,
        allocate_times: u64,
        allocate_latency: u64,
        pread_times: u64,
        pread_latency: u64,
        pwrite_times: u64,
        pwrite_latency: u64,
    }

    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    struct GetReq {
        chunk_id: &'static [u8],
        chunk_ptr: *const Chunk,
        update_primary_ts: bool,
        update_secondary_ts: bool,
    }

    /// Query [begin, end) using original IDs, including their namespace prefix.
    /// A range must stay within one namespace and one encoding region. Markers >=
    /// 0x80 (the first byte after prefix_len) return ascending IDs; lower markers
    /// preserve legacy ordering. Ending exactly at the 0x80 boundary is allowed
    /// for a legacy range. Different batch ranges may use different regions.
    /// Invalid ranges fail the whole batch, including those with a zero count.
    /// With a positive max_count, end == begin + one zero byte selects begin only.
    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    struct BatchQueryRange {
        begin: &'static [u8],
        end: &'static [u8],
        max_count: u64,
    }

    /// One namespace to query. Both borrows must remain valid during the call.
    /// The prefix must have exactly engine.prefix_len bytes; engines may repeat
    /// with different prefixes. All sources must share the same prefix_len.
    #[derive(Clone, Copy)]
    struct MergeQuerySource<'a> {
        engine: &'a Engine,
        prefix: &'a [u8],
    }

    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    struct RawMeta {
        pos: u64,
        chain_ver: u32,
        chunk_ver: u32,
        len: u32,
        checksum: u32,
        timestamp: u64,
        last_request_id: u64,
        last_client_low: u64,
        last_client_high: u64,
    }

    /// Identity of the client request that prepared a pending write.
    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    struct RawPendingRequest {
        client_low: u64,
        client_high: u64,
        request_id: u64,
    }

    /// Logical positions ordered by the committed key's inverted-byte ordering.
    #[repr(u8)]
    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    enum RawSyncChunkBoundaryKind {
        Start = 0,
        ChunkId = 1,
        End = 2,
    }

    #[derive(Clone, PartialEq, Eq, Debug)]
    struct RawSyncChunkBoundary {
        kind: RawSyncChunkBoundaryKind,
        /// Namespace-relative ID; must be empty for Start and End.
        chunk_id: Vec<u8>,
    }

    /// Independent of RawMeta's layout; contains only fields needed by resync.
    #[derive(Clone, Copy, PartialEq, Eq, Debug)]
    struct RawSyncChunkMeta {
        chain_ver: u32,
        chunk_ver: u32,
        checksum: u32,
        uncommitted: bool,
    }

    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    struct RawUsedSize {
        allocated_size: u64,
        reserved_size: u64,
        position_count: u64,
        position_rc: u64,
        /// Number of fully occupied groups for this chunk size.
        full_groups: u64,
        /// Number of partially used groups for this chunk size.
        active_groups: u64,
        /// Number of fallocated-but-empty groups waiting to be used.
        empty_groups: u64,
    }

    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    struct FdAndOffset {
        normal_fd: i32,
        direct_fd: i32,
        offset: u64,
    }

    /// One physical extent in logical order. The Chunk owns its disk reservation
    /// and must remain alive until every asynchronous read has completed.
    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    struct RawReadExtent {
        normal_fd: i32,
        direct_fd: i32,
        offset: u64,
        length: u32,
    }

    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    pub struct RocksDBMetrics {
        pub commit_prepare_latency: u64,
        pub persist_prepare_latency: u64,
        pub update_latency: u64,
        pub commit_finish_latency: u64,
        pub persist_finish_latency: u64,
        pub write_batch_len: u64,
        /// Serialized write batch size in bytes, including its header and record encoding.
        pub write_batch_bytes: u64,
    }

    #[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
    pub struct CompactGroupsResult {
        /// Successfully scanned groups that relocated at least one chunk.
        pub compacted_groups: usize,
        /// Bytes passed to chunk-file writes by this call, including slot padding.
        /// Failed writes count at their requested length.
        pub write_bytes: u64,
    }

    extern "Rust" {
        type Engine;
        fn create(
            path: &str,
            option: &EngineOption,
            out_error_kind: &mut u8,
            error: Pin<&mut CxxString>,
        ) -> *mut Engine;
        fn release(engine: Box<Engine>);

        /// Merge committed chunks by namespace-relative ID in [begin, end).
        /// Bounds exclude the namespace and must start with a byte >= 0x80.
        /// max_count applies to the combined result, whose IDs retain prefixes.
        /// Equal suffixes are retained in source order. Each source has its own
        /// snapshot; there is no atomic snapshot across engines. Clears error
        /// before querying; check it before using the returned RawChunks.
        fn merge_query_raw_chunks(
            sources: &[MergeQuerySource<'_>],
            begin: &[u8],
            end: &[u8],
            max_count: u64,
            error: Pin<&mut CxxString>,
        ) -> Box<RawChunks>;

        fn raw_used_size(&self) -> RawUsedSize;
        /// Number of entries in the in-memory metadata LRU cache.
        fn raw_meta_cache_len(&self) -> u64;
        /// `rocksdb.db.get.micros` count and microseconds since the previous call to this
        /// method; the count is the number of point lookups, and iterator scans are not
        /// included.
        /// Empty below `kExceptDetailedTimers`. First call covers lookups since open. Engine
        /// clones share this histogram's baseline.
        fn take_raw_rocksdb_db_get_count_micros(&self) -> RocksDBHistogramCountMicros;
        /// `rocksdb.db.seek.micros` count and microseconds since the previous call to this
        /// method; the count is the number of timed keyed seeks (`Seek` and `SeekForPrev`).
        /// `Next` does not contribute. Empty below `kExceptDetailedTimers`. First call covers
        /// seeks since open. Engine clones share this histogram's baseline.
        fn take_raw_rocksdb_db_seek_count_micros(&self) -> RocksDBHistogramCountMicros;
        /// `rocksdb.block.cache.hit` since the previous call to this method; total block
        /// cache hits, for example data blocks, index and filter blocks, and compression
        /// dictionaries. First call covers hits since open. Engine clones share this
        /// counter's baseline.
        fn take_raw_rocksdb_block_cache_hit_count(&self) -> u64;
        /// `rocksdb.block.cache.miss` since the previous call to this method; total block
        /// cache misses. A miss may still be served from the page cache. First call covers
        /// misses since open. Engine clones share this counter's baseline.
        fn take_raw_rocksdb_block_cache_miss_count(&self) -> u64;
        /// Write bytes since the previous call to this method; all writers of this DB are
        /// included. First call covers writes since open. Engine clones share this
        /// counter's baseline.
        fn take_raw_rocksdb_db_write_bytes(&self) -> u64;
        /// `rocksdb.db.write.micros` count and microseconds since the previous call to this
        /// method; each write records its full duration, WAL sync included, and every writer
        /// of this DB counts. Empty below `kExceptDetailedTimers`. First call covers calls
        /// since open. Engine clones share this histogram's baseline.
        fn take_raw_rocksdb_db_write_count_micros(&self) -> RocksDBHistogramCountMicros;
        /// `rocksdb.wal.file.sync.micros` count and microseconds since the previous call to
        /// this method; each WAL sync is timed once, so the count is syncs rather than
        /// writers. Empty below `kExceptDetailedTimers`. First call covers syncs since open.
        /// Engine clones share this histogram's baseline.
        fn take_raw_rocksdb_wal_sync_count_micros(&self) -> RocksDBHistogramCountMicros;
        /// Immutable memtables waiting to be flushed, current value. Writers stall once this
        /// reaches `max_write_buffer_number`.
        fn raw_rocksdb_immutable_memtable_count(&self) -> u64;
        /// Flush write bytes since the previous call to this method; excludes compactions.
        /// First call covers writes since open. Engine clones share this counter's baseline.
        /// Advances only the flush baseline; compaction sampling is independent.
        fn take_raw_rocksdb_flush_write_bytes(&self) -> u64;
        /// Files in level 0, current value.
        fn raw_rocksdb_level0_file_count(&self) -> u64;
        /// Compaction write bytes since the previous call to this method; excludes flushes.
        /// First call covers writes since open. Engine clones share this counter's baseline.
        /// Progress is published in batches, so short-interval rates can be uneven.
        fn take_raw_rocksdb_compaction_write_bytes(&self) -> u64;
        /// `rocksdb.stall.micros` since the previous call to this method. First call covers
        /// stalls since open. Engine clones share this counter's baseline.
        fn take_raw_rocksdb_stall_micros(&self) -> u64;
        fn set_meta_cache_max_size(&self, max_size: u64);
        /// Change the RocksDB statistics level of the open engine, numbered as in
        /// `EngineOption::stats_level`.
        fn set_rocksdb_stats_level_cxx(
            &self,
            rocksdb_stats_level: u8,
            error: Pin<&mut CxxString>,
        ) -> bool;
        fn allocate_groups(&self, min_remain: usize, max_remain: usize, batch_size: usize)
            -> usize;
        fn allocate_ultra_groups(
            &self,
            min_remain: usize,
            max_remain: usize,
            batch_size: usize,
        ) -> usize;
        /// Select up to one group per eligible size class whose free slot bytes
        /// exceed max_reserved_bytes.
        fn compact_groups(&self, max_reserved_bytes: u64, ultra_group: bool)
            -> CompactGroupsResult;

        fn set_allow_to_allocate(&self, val: bool);
        fn speed_up_quit(&self);

        fn get_raw_chunk(&self, chunk_id: &[u8], error: Pin<&mut CxxString>) -> *const Chunk;
        fn get_raw_chunks(
            &self,
            reqs: &mut [GetReq],
            allow_uncommitted: bool,
            error: Pin<&mut CxxString>,
        ) -> bool;
        /// Snapshot the Rust Arc strong count; null returns zero.
        /// Keep the owning get_raw_chunk/get_raw_chunks reference alive during
        /// this call. Do not pass a borrowed WritingChunk::raw_chunk pointer.
        unsafe fn raw_chunk_strong_count(&self, chunk: *const Chunk) -> usize;
        /// Create a weak identity while holding an owning read reference from
        /// get_raw_chunk/get_raw_chunks. Null yields an expired identity.
        /// WritingChunk::raw_chunk is a borrowed pointer and is ineligible.
        unsafe fn downgrade_raw_chunk(&self, chunk: *const Chunk) -> Box<WeakChunk>;
        unsafe fn release_raw_chunk(&self, chunk: *const Chunk);
        unsafe fn release_writing_chunk(&self, chunk: *mut WritingChunk);

        fn update_raw_chunk(
            &self,
            chunk_id: &[u8],
            req: Pin<&mut UpdateReq>,
            error: Pin<&mut CxxString>,
        ) -> *mut WritingChunk;

        fn persist_raw_chunks(
            &self,
            chunks: &[*const WritingChunk],
            sync: bool,
            metrics: Pin<&mut RocksDBMetrics>,
            error: Pin<&mut CxxString>,
        );

        unsafe fn commit_raw_chunk(
            &self,
            new_chunk: *mut WritingChunk,
            sync: bool,
            error: Pin<&mut CxxString>,
        );

        /// Consumes every handle, including on error. Each pointer must be a distinct,
        /// non-null owning handle from this engine's successful persist. The caller
        /// must retain exclusive access to these chunk IDs throughout the call.
        unsafe fn discard_raw_chunks(
            &self,
            chunks: &[*mut WritingChunk],
            error: Pin<&mut CxxString>,
        );

        unsafe fn commit_raw_chunks(
            &self,
            reqs: &[*mut WritingChunk],
            sync: bool,
            metrics: Pin<&mut RocksDBMetrics>,
            error: Pin<&mut CxxString>,
        );

        unsafe fn persist_and_commit_raw_chunks(
            &self,
            persist_chunks: &[*const WritingChunk],
            commit_reqs: &[*mut WritingChunk],
            sync: bool,
            metrics: Pin<&mut RocksDBMetrics>,
            error: Pin<&mut CxxString>,
        );

        fn query_raw_chunks(
            &self,
            begin: &[u8],
            end: &[u8],
            max_count: u64,
            error: Pin<&mut CxxString>,
        ) -> Box<RawChunks>;

        fn query_all_raw_chunks(&self, prefix: &[u8], error: Pin<&mut CxxString>)
            -> Box<RawChunks>;

        /// Scan a fresh view of one namespace. Empty begin starts the scan. Otherwise
        /// begin is an inclusive full ID with the requested prefix, as returned by chunk_id.
        /// Up to 2^22 distinct records may be returned. Requests above that limit succeed
        /// when the actual result fits. For smaller pages request one extra entry and copy
        /// the first unconsumed ID for the next call. A valid zero limit returns an empty page.
        /// Check error before reading RawChunks. invalid_arg identifies a bad cursor, prefix
        /// or oversized result.
        /// Pending deletions and retained aborted writes are included as uncommitted.
        /// chunk_capacity includes every extent. chunk_inline_data and chunk_fragment_checksums
        /// return empty slices for all entries, including inline chunks.
        fn query_raw_chunk_metadata_page(
            &self,
            prefix: &[u8],
            begin: &[u8],
            max_count: u32,
            invalid_arg: &mut bool,
            error: Pin<&mut CxxString>,
        ) -> Box<RawChunks>;

        /// Fresh coordinated view of [begin, covered_end); max_committed must be > 0.
        /// Writing entries can increase len() beyond max_committed. Check error first.
        fn query_raw_sync_chunk_page(
            &self,
            prefix: &[u8],
            begin: &RawSyncChunkBoundary,
            upper_bound: &RawSyncChunkBoundary,
            max_committed: u64,
            error: Pin<&mut CxxString>,
        ) -> Box<RawSyncChunkPage>;

        fn query_raw_chunks_by_timestamp(
            &self,
            prefix: &[u8],
            begin: u64,
            end: u64,
            last_chunk_id: &[u8],
            max_count: u64,
            error: Pin<&mut CxxString>,
        ) -> Box<RawChunks>;

        fn batch_query_raw_chunks(
            &self,
            ranges: &[BatchQueryRange],
            error: Pin<&mut CxxString>,
        ) -> Box<RawBatchChunks>;

        fn raw_batch_remove(
            &self,
            prefix: &[u8],
            max_count: u64,
            error: Pin<&mut CxxString>,
        ) -> u64;

        fn query_raw_used_size(&self, prefix: &[u8], error: Pin<&mut CxxString>) -> u64;

        fn query_uncommitted_raw_chunks(
            &self,
            prefix: &[u8],
            error: Pin<&mut CxxString>,
        ) -> Box<RawChunks>;

        fn handle_uncommitted_raw_chunks(
            &self,
            prefix: &[u8],
            chain_ver: u32,
            error: Pin<&mut CxxString>,
        ) -> Box<RawChunks>;

        /// Returns false if the chunk has no pending write.
        fn raw_pending_request(&self, chunk_id: &[u8], request: &mut RawPendingRequest) -> bool;

        /// Aborted writes of the request that prepared the pending write of this chunk.
        fn query_pending_raw_batch(&self, chunk_id: &[u8]) -> Box<RawChunks>;

        /// Take over an aborted write under the exclusive lock of its chunk. The result is
        /// owned like the one of update_raw_chunk and is already persisted. Returns null
        /// without an error if there is no pending write.
        fn reopen_pending_raw_chunk(
            &self,
            chunk_id: &[u8],
            error: Pin<&mut CxxString>,
        ) -> *mut WritingChunk;

        /// Discard pending writes for an exact configured prefix after a successful open.
        /// Call only after deciding to abandon recovery, with exclusive startup access,
        /// before normal writes or background maintenance. Check error before the count.
        fn discard_uncommitted_raw_chunks(&self, prefix: &[u8], error: Pin<&mut CxxString>) -> u64;

        fn raw_count_chunk_sizes(
            &self,
            chunk_size_list: Pin<&mut CxxVector<u64>>,
            used_size_list: Pin<&mut CxxVector<RawUsedSize>>,
        );

        fn raw_start_backfill_worker(&self);
        fn raw_stop_backfill_worker(&self);
        fn raw_query_backfill_status(&self) -> Box<RawBackfillStatus>;

        fn raw_sync_and_clear_dirty_chunks(
            &self,
            out_error_kind: &mut u8,
            error: Pin<&mut CxxString>,
        ) -> u64;
        fn raw_check_dirty_chunks_on_load(
            &self,
            force_verify: bool,
            out_error_kind: &mut u8,
            error: Pin<&mut CxxString>,
        ) -> bool;
        fn raw_count_dirty_chunks(&self, error: Pin<&mut CxxString>) -> u64;
    }

    extern "Rust" {
        type LogGuard;
        fn init_log(path: &str, error: Pin<&mut CxxString>) -> *mut LogGuard;
    }

    extern "Rust" {
        type Chunk;
        fn raw_meta(&self) -> &RawMeta;
        fn capacity(&self) -> u32;
        fn raw_etag(&self) -> &[u8];
        fn uncommitted(&self) -> bool;
        fn raw_inline_data(&self) -> &[u8];
        fn raw_fragment_checksums(&self) -> &[u32];
        /// Return the raw u64 encoding of the chunk's access_timestamp.
        /// High 32 bits = primary_ts (seconds), low 32 bits = secondary_ts (seconds).
        fn raw_access_timestamp(&self) -> u64;
        /// Return the access_count of the chunk.
        fn raw_access_count(&self) -> u32;
        fn fd_and_offset(&self) -> FdAndOffset;
        /// All physical extents in logical order, including allocated tail padding.
        fn read_extents(&self) -> Vec<RawReadExtent>;
    }

    extern "Rust" {
        type WeakChunk;
        /// Compare against the live Chunk held by the current read request.
        fn matches(&self, current: &Chunk) -> bool;
        /// True once this Chunk has no strong owners.
        fn expired(&self) -> bool;
    }

    extern "Rust" {
        type WritingChunk;
        fn raw_meta(&self) -> &RawMeta;
        fn raw_etag(&self) -> &[u8];
        fn uncommitted(&self) -> bool;
        fn raw_inline_data(&self) -> &[u8];
        fn raw_fragment_checksums(&self) -> &[u32];
        /// Return the raw u64 encoding of the chunk's access_timestamp.
        /// High 32 bits = primary_ts (seconds), low 32 bits = secondary_ts (seconds).
        fn raw_access_timestamp(&self) -> u64;
        /// Return the access_count of the chunk.
        fn raw_access_count(&self) -> u32;
        fn raw_chunk(&self) -> *const Chunk;
        fn raw_is_remove(&self) -> bool;
        fn set_chain_ver(&mut self, chain_ver: u32);
    }

    extern "Rust" {
        type RawChunks;
        fn len(&self) -> usize;
        fn chunk_id(&self, pos: usize) -> &[u8];
        fn chunk_meta(&self, pos: usize) -> &RawMeta;
        fn chunk_capacity(&self, pos: usize) -> u32;
        fn chunk_etag(&self, pos: usize) -> &[u8];
        fn chunk_uncommitted(&self, pos: usize) -> bool;
        fn chunk_inline_data(&self, pos: usize) -> &[u8];
        fn chunk_fragment_checksums(&self, pos: usize) -> &[u32];
        fn chunk_access_timestamp(&self, pos: usize) -> u64;
        fn chunk_access_count(&self, pos: usize) -> u32;
    }

    extern "Rust" {
        type RawBatchChunks;
        fn range_count(&self) -> usize;
        fn range_len(&self, range_idx: usize) -> usize;
        fn total_chunk_count(&self) -> usize;
        fn chunk_id(&self, range_idx: usize, pos: usize) -> &[u8];
        fn chunk_meta(&self, range_idx: usize, pos: usize) -> &RawMeta;
        fn chunk_capacity(&self, range_idx: usize, pos: usize) -> u32;
        fn chunk_etag(&self, range_idx: usize, pos: usize) -> &[u8];
        fn chunk_uncommitted(&self, range_idx: usize, pos: usize) -> bool;
        fn chunk_inline_data(&self, range_idx: usize, pos: usize) -> &[u8];
        fn chunk_fragment_checksums(&self, range_idx: usize, pos: usize) -> &[u32];
        fn chunk_access_timestamp(&self, range_idx: usize, pos: usize) -> u64;
        fn chunk_access_count(&self, range_idx: usize, pos: usize) -> u32;
    }

    extern "Rust" {
        type RawSyncChunkPage;
        fn len(&self) -> usize;
        /// Borrowed namespace-relative ID; pos must be less than len().
        fn chunk_id(&self, pos: usize) -> &[u8];
        /// Metadata is returned by value; pos must be less than len().
        fn chunk_meta(&self, pos: usize) -> RawSyncChunkMeta;
        /// Owned logical cursor, reusable after this page is destroyed.
        fn covered_end(&self) -> RawSyncChunkBoundary;
        fn reached_upper_bound(&self) -> bool;
    }

    extern "Rust" {
        type RawBackfillStatus;
        fn is_running(&self) -> bool;
        fn remaining(&self) -> u64;
        fn processed(&self) -> u64;
        fn skipped(&self) -> u64;
        fn has_error(&self) -> bool;
        fn error(&self) -> &str;
    }
}

static_assertions::const_assert_eq!(
    std::mem::align_of::<ChunkMeta>(),
    std::mem::align_of::<ffi::RawMeta>()
);
static_assertions::const_assert_eq!(
    std::mem::size_of::<UsedSize>(),
    std::mem::size_of::<ffi::RawUsedSize>()
);
static_assertions::const_assert_eq!(
    std::mem::align_of::<UsedSize>(),
    std::mem::align_of::<ffi::RawUsedSize>()
);
static_assertions::const_assert_eq!(
    std::mem::size_of::<&WritingChunk>(),
    std::mem::size_of::<*const WritingChunk>()
);
static_assertions::const_assert_eq!(
    std::mem::align_of::<&WritingChunk>(),
    std::mem::align_of::<*const WritingChunk>()
);

#[cfg(test)]
mod discard_uncommitted_tests {
    use super::*;

    #[test]
    fn raw_discard_uncommitted_reports_count_and_prefix_errors() {
        const PAYLOAD: &[u8] = b"pending";
        let dir = tempfile::tempdir().unwrap();
        let mut config = EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        };
        {
            let engine = Engine::open(&config).unwrap();
            let writing = engine
                .update_chunk(
                    b"pa",
                    &mut UpdateReq {
                        inline_chunk: true,
                        data: PAYLOAD.as_ptr() as u64,
                        length: PAYLOAD.len() as u32,
                        without_checksum: true,
                        ..Default::default()
                    },
                )
                .unwrap();
            engine
                .persist_chunks(&[&writing], false, &mut Default::default())
                .unwrap();
        }
        config.create = false;
        let engine = Engine::open(&config).unwrap();
        ::cxx::let_cxx_string!(error = "stale error");
        assert_eq!(
            engine.discard_uncommitted_raw_chunks(b"", error.as_mut()),
            0
        );
        assert!(!error.is_empty());
        assert!(!error.to_str().unwrap().contains("stale error"));
        assert_eq!(engine.query_uncommitted_chunks(b"p").unwrap().len(), 1);

        assert_eq!(
            engine.discard_uncommitted_raw_chunks(b"p", error.as_mut()),
            1
        );
        assert!(error.is_empty());
        assert!(engine.query_uncommitted_chunks(b"p").unwrap().is_empty());
        assert_eq!(
            engine.discard_uncommitted_raw_chunks(b"p", error.as_mut()),
            0
        );
        assert!(error.is_empty());
    }
}

#[cfg(test)]
mod metadata_page_tests {
    use super::*;

    #[test]
    fn raw_metadata_page_preserves_extent_capacity() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();
        let id = b"p:extents";
        let data = vec![0x5a; FRAGMENT_SIZE];
        let checksum = crc32c::crc32c(&data);
        let append = |offset| UpdateReq {
            offset,
            data: data.as_ptr() as u64,
            length: data.len() as u32,
            checksum,
            use_normal_fd: true,
            ..Default::default()
        };
        engine.update(id, &mut append(0)).unwrap();
        let writing = engine
            .update_chunk(id, &mut append(data.len() as u32))
            .unwrap();
        let meta = writing.chunk.meta();
        assert_eq!(meta.positions().count(), 2);
        assert_eq!(meta.fragment_checksums.as_slice(), &[checksum; 2]);
        let expected_capacity = meta.capacity();
        engine
            .persist_chunks(&[&writing], false, &mut Default::default())
            .unwrap();

        let check_page = |uncommitted| {
            ::cxx::let_cxx_string!(error = "");
            let mut invalid_arg = true;
            let page =
                engine.query_raw_chunk_metadata_page(b"p", id, 1, &mut invalid_arg, error.as_mut());
            assert!(!invalid_arg);
            assert!(error.is_empty(), "{error}");
            assert_eq!(page.len(), 1);
            assert_eq!(page.chunk_id(0), id);
            assert_eq!(page.chunk_uncommitted(0), uncommitted);
            assert_eq!(page.chunk_capacity(0), expected_capacity);
            assert!(page.chunk_fragment_checksums(0).is_empty());
        };
        check_page(true);
        engine.commit_chunk(writing, false).unwrap();
        check_page(false);
    }

    #[test]
    fn raw_metadata_page_distinguishes_invalid_requests_from_storage_errors() {
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();
        let mut invalid_arg = false;
        ::cxx::let_cxx_string!(error = "");
        let page = engine.query_raw_chunk_metadata_page(
            b"p",
            b"qbad",
            1,
            &mut invalid_arg,
            error.as_mut(),
        );
        assert_eq!(page.len(), 0);
        assert!(invalid_arg && !error.is_empty());
        let mut batch = RocksDB::new_write_batch();
        batch.put(MetaKey::chunk_meta_key(b"pbad", 1), [0xff]);
        engine.meta_store.write(batch, false).unwrap();
        let page =
            engine.query_raw_chunk_metadata_page(b"p", b"", 1, &mut invalid_arg, error.as_mut());
        assert_eq!(page.len(), 0);
        assert!(!invalid_arg && !error.is_empty());
    }
}

#[cfg(test)]
mod merge_query_tests {
    use super::*;

    fn open_engine(prefix_len: usize) -> (tempfile::TempDir, Engine) {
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

    fn write_inline(engine: &Engine, id: &[u8], chain_ver: u32) {
        const PAYLOAD: &[u8] = b"merge query payload";
        engine
            .update(
                id,
                &mut UpdateReq {
                    inline_chunk: true,
                    data: PAYLOAD.as_ptr() as u64,
                    length: PAYLOAD.len() as u32,
                    checksum: crc32c::crc32c(PAYLOAD),
                    chain_ver,
                    ..Default::default()
                },
            )
            .unwrap();
    }

    #[test]
    fn raw_merge_query_retains_full_ids_and_owned_metadata() {
        let (_dir_a, engine_a) = open_engine(1);
        let (_dir_b, engine_b) = open_engine(1);
        for id in [b"z\x80a", b"z\x80c"] {
            write_inline(&engine_a, id, 11);
        }
        for id in [b"a\x80a", b"a\x80b"] {
            write_inline(&engine_b, id, 22);
        }
        // This neighboring namespace must not contribute any result.
        write_inline(&engine_a, b"y\x80", 33);

        ::cxx::let_cxx_string!(error = "stale error");
        let result = {
            // Prefix storage is borrowed for this call, without a 'static lifetime.
            let prefix_a = vec![b'z'];
            let prefix_b = vec![b'a'];
            let sources = [
                ffi::MergeQuerySource {
                    engine: &engine_a,
                    prefix: &prefix_a,
                },
                ffi::MergeQuerySource {
                    engine: &engine_b,
                    prefix: &prefix_b,
                },
            ];
            merge_query_raw_chunks(&sources, b"\x80", b"\x81", 3, error.as_mut())
        };
        assert!(error.is_empty(), "{}", error.to_string_lossy());
        drop(engine_a);
        drop(engine_b);

        assert_eq!(result.len(), 3);
        for (pos, (id, chain_ver)) in [
            (b"z\x80a".as_slice(), 11),
            (b"a\x80a".as_slice(), 22),
            (b"a\x80b".as_slice(), 22),
        ]
        .into_iter()
        .enumerate()
        {
            assert_eq!(result.chunk_id(pos), id);
            assert_eq!(result.chunk_meta(pos).chain_ver, chain_ver);
            assert_eq!(result.chunk_inline_data(pos), b"merge query payload");
            assert_eq!(
                result.chunk_etag(pos),
                result.chunk_meta(pos).checksum.to_le_bytes()
            );
            assert!(!result.chunk_uncommitted(pos));
        }
    }

    #[test]
    fn raw_merge_query_validates_all_sources_and_propagates_errors() {
        let (_dir_a, engine_a) = open_engine(1);
        let (_dir_b, engine_b) = open_engine(2);
        let source = ffi::MergeQuerySource {
            engine: &engine_a,
            prefix: b"a",
        };
        ::cxx::let_cxx_string!(error = "");
        for (begin, end) in [
            (b"".as_slice(), b"\x81".as_slice()),
            (b"\x7f".as_slice(), b"\x81".as_slice()),
            (b"\x80".as_slice(), b"".as_slice()),
            (b"\x80".as_slice(), b"\x7f".as_slice()),
        ] {
            let result = merge_query_raw_chunks(&[source], begin, end, 0, error.as_mut());
            assert!(!error.is_empty());
            assert_eq!(result.len(), 0);
        }

        for invalid in [
            ffi::MergeQuerySource {
                engine: &engine_a,
                prefix: b"aa",
            },
            ffi::MergeQuerySource {
                engine: &engine_b,
                prefix: b"bb",
            },
        ] {
            let result =
                merge_query_raw_chunks(&[source, invalid], b"\x80", b"\x81", 0, error.as_mut());
            assert!(!error.is_empty());
            assert_eq!(result.len(), 0);
        }

        let result = merge_query_raw_chunks(&[source], b"\x80", b"\x81", 0, error.as_mut());
        assert!(error.is_empty(), "{}", error.to_string_lossy());
        assert_eq!(result.len(), 0);

        write_inline(&engine_a, b"a\x80a", 1);
        let mut corrupt = RocksDB::new_write_batch();
        corrupt.put(MetaKey::chunk_meta_key(b"b\x80b", 1), [0xff]);
        engine_a.meta_store.write(corrupt, false).unwrap();
        let result = merge_query_raw_chunks(
            &[
                source,
                ffi::MergeQuerySource {
                    engine: &engine_a,
                    prefix: b"b",
                },
            ],
            b"\x80",
            b"\x81",
            2,
            error.as_mut(),
        );
        assert!(error.to_str().unwrap().contains("SerializationError"));
        assert_eq!(result.len(), 0);

        let result = merge_query_raw_chunks(&[], b"\x80", b"\x81", 10, error.as_mut());
        assert!(error.is_empty(), "{}", error.to_string_lossy());
        assert_eq!(result.len(), 0);
    }
}

#[cfg(test)]
mod batch_query_tests {
    use super::*;

    #[test]
    fn raw_batch_query_transparently_supports_ordered_ids() {
        const PAYLOAD: &[u8] = b"inline payload";
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();
        let checksum = crc32c::crc32c(PAYLOAD);
        for id in [
            b"\xeea0".as_slice(),
            b"\xeea1",
            b"\xee\x80a",
            b"\xee\x80a\0",
            b"\xee\x80a\0\xff",
            b"\xee\x81",
            b"\xee\xff\0",
            b"\xee\xffmissing\0",
        ] {
            engine
                .update(
                    id,
                    &mut UpdateReq {
                        inline_chunk: true,
                        data: PAYLOAD.as_ptr() as _,
                        length: PAYLOAD.len() as _,
                        checksum,
                        chain_ver: 7,
                        ..Default::default()
                    },
                )
                .unwrap();
        }
        type QueryCase = (&'static [u8], &'static [u8], u64, &'static [&'static [u8]]);
        const CASES: &[QueryCase] = &[
            (b"\xee\x80", b"\xee\x82", 2, &[b"\xee\x80a", b"\xee\x80a\0"]),
            (
                b"\xee\x80",
                b"\xee\x82",
                u64::MAX,
                &[
                    b"\xee\x80a",
                    b"\xee\x80a\0",
                    b"\xee\x80a\0\xff",
                    b"\xee\x81",
                ],
            ),
            (b"\xee\x80a", b"\xee\x80a\0", 2, &[b"\xee\x80a"]),
            (b"\xee\xffmissing", b"\xee\xffmissing\0", 2, &[]),
            // The exclusive boundary does not include any new-region ID.
            (b"\xeea", b"\xee\x80", 10, &[b"\xeea1", b"\xeea0"]),
            (b"\xee\x80", b"\xee\x82", 0, &[]),
            (b"\xee\x82", b"\xee\x80", 10, &[]),
        ];
        let ranges: Vec<_> = CASES
            .iter()
            .map(|&(begin, end, max_count, _)| ffi::BatchQueryRange {
                begin,
                end,
                max_count,
            })
            .collect();
        ::cxx::let_cxx_string!(error = "");
        let result = engine.batch_query_raw_chunks(&ranges, error.as_mut());
        assert!(error.is_empty(), "{}", error.to_string_lossy());
        assert_eq!(result.range_count(), CASES.len());
        for (range_idx, &(begin, end, max_count, expected_ids)) in CASES.iter().enumerate() {
            let single = engine.query_raw_chunks(begin, end, max_count, error.as_mut());
            assert!(error.is_empty(), "{}", error.to_string_lossy());
            assert_eq!(single.vec, result.chunks[range_idx]);
            assert_eq!(result.range_len(range_idx), expected_ids.len());
            for (pos, id) in expected_ids.iter().enumerate() {
                assert_eq!(result.chunk_id(range_idx, pos), *id);
                let meta = result.chunk_meta(range_idx, pos);
                assert_eq!(meta.chain_ver, 7);
                assert_eq!(meta.len, PAYLOAD.len() as u32);
                assert_eq!(meta.checksum, checksum);
                assert_eq!(result.chunk_etag(range_idx, pos), checksum.to_le_bytes());
                assert_eq!(result.chunk_inline_data(range_idx, pos), PAYLOAD);
            }
        }

        for (begin, end) in [
            (b"\xeea".as_slice(), b"\xee\x80a".as_slice()),
            (b"\xee\x80".as_slice(), b"\xef\x81".as_slice()),
            (b"".as_slice(), b"\xee\x80".as_slice()),
        ] {
            for max_count in [0, 1] {
                error.as_mut().clear();
                let invalid = engine.query_raw_chunks(begin, end, max_count, error.as_mut());
                assert!(!error.is_empty());
                assert!(invalid.vec.is_empty());

                error.as_mut().clear();
                let mixed = [
                    ranges[0],
                    ffi::BatchQueryRange {
                        begin,
                        end,
                        max_count,
                    },
                ];
                let invalid = engine.batch_query_raw_chunks(&mixed, error.as_mut());
                assert!(!error.is_empty());
                assert_eq!(invalid.range_count(), 0);
            }
        }
    }

    #[test]
    fn raw_batch_query_mixes_ranges_and_exact_points() {
        const PAYLOAD: &[u8] = b"inline payload";
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        })
        .unwrap();
        let checksum = crc32c::crc32c(PAYLOAD);
        for chunk_id in [
            b"a0".as_slice(),
            b"a1",
            b"a2",
            b"b\0\xff",
            b"b\0\xff\0",
            b"missing\0",
        ] {
            engine
                .update(
                    chunk_id,
                    &mut UpdateReq {
                        inline_chunk: true,
                        data: PAYLOAD.as_ptr() as u64,
                        length: PAYLOAD.len() as u32,
                        checksum,
                        chain_ver: 7,
                        ..Default::default()
                    },
                )
                .unwrap();
        }

        let ranges = [
            ffi::BatchQueryRange {
                begin: b"a",
                end: b"b",
                max_count: 2,
            },
            // Storage RPCs request one extra result to detect pagination.
            ffi::BatchQueryRange {
                begin: b"a1",
                end: b"a1\0",
                max_count: 2,
            },
            // The exclusive endpoint exists, but the requested point does not.
            ffi::BatchQueryRange {
                begin: b"missing",
                end: b"missing\0",
                max_count: 2,
            },
            ffi::BatchQueryRange {
                begin: b"b\0\xff",
                end: b"b\0\xff\0",
                max_count: u64::MAX,
            },
            // A count limit of one still uses reverse order for a wider range.
            ffi::BatchQueryRange {
                begin: b"a",
                end: b"b",
                max_count: 1,
            },
            ffi::BatchQueryRange {
                begin: b"a0",
                end: b"a0\0",
                max_count: 1,
            },
            ffi::BatchQueryRange {
                begin: b"a1",
                end: b"a1\0",
                max_count: 0,
            },
        ];
        ::cxx::let_cxx_string!(error = "");
        let result = engine.batch_query_raw_chunks(&ranges, error.as_mut());
        assert!(error.is_empty(), "{}", error.to_string_lossy());

        let expected: [&[&[u8]]; 7] = [
            &[b"a2", b"a1"],
            &[b"a1"],
            &[],
            &[b"b\0\xff"],
            &[b"a2"],
            &[b"a0"],
            &[],
        ];
        assert_eq!(result.range_count(), ranges.len());
        assert_eq!(result.total_chunk_count(), 6);
        for (range_idx, expected_ids) in expected.iter().enumerate() {
            assert_eq!(result.range_len(range_idx), expected_ids.len());
            for (pos, expected_id) in expected_ids.iter().enumerate() {
                assert_eq!(result.chunk_id(range_idx, pos), *expected_id);
                let meta = result.chunk_meta(range_idx, pos);
                assert_eq!(meta.chain_ver, 7);
                assert_eq!(meta.len, PAYLOAD.len() as u32);
                assert_eq!(meta.checksum, checksum);
                assert_eq!(result.chunk_etag(range_idx, pos), checksum.to_le_bytes());
                assert_eq!(result.chunk_inline_data(range_idx, pos), PAYLOAD);
                assert!(!result.chunk_uncommitted(range_idx, pos));
            }
        }
    }
}

#[cfg(test)]
mod sync_page_tests {
    use super::*;

    #[test]
    fn sync_boundary_roundtrip_and_validation() {
        for boundary in [
            SyncChunkBoundary::Start,
            SyncChunkBoundary::ChunkId([].as_slice().into()),
            SyncChunkBoundary::ChunkId([0xff, 0x00, 0xff].as_slice().into()),
            SyncChunkBoundary::End,
        ] {
            let raw = ffi::RawSyncChunkBoundary::from(&boundary);
            assert_eq!(SyncChunkBoundary::try_from(&raw).unwrap(), boundary);
        }

        for kind in [
            ffi::RawSyncChunkBoundaryKind::Start,
            ffi::RawSyncChunkBoundaryKind::End,
            ffi::RawSyncChunkBoundaryKind { repr: 0xff },
        ] {
            let raw = ffi::RawSyncChunkBoundary {
                kind,
                chunk_id: vec![0],
            };
            assert!(matches!(
                SyncChunkBoundary::try_from(&raw),
                Err(Error::InvalidArg(_))
            ));
        }
        let unknown = ffi::RawSyncChunkBoundary {
            kind: ffi::RawSyncChunkBoundaryKind { repr: 3 },
            chunk_id: Vec::new(),
        };
        assert!(matches!(
            SyncChunkBoundary::try_from(&unknown),
            Err(Error::InvalidArg(_))
        ));
    }

    #[test]
    fn raw_sync_page_accessors_preserve_fields_and_owned_cursor() {
        let page = RawSyncChunkPage(SyncChunkPage {
            entries: vec![(
                [0xff, 0x00].as_slice().into(),
                SyncChunkMeta {
                    chain_ver: 11,
                    chunk_ver: 22,
                    checksum: 0x1234_5678,
                    uncommitted: true,
                },
            )],
            covered_end: SyncChunkBoundary::ChunkId([0x00, 0xff].as_slice().into()),
            reached_upper_bound: false,
        });
        assert_eq!(page.len(), 1);
        assert_eq!(page.chunk_id(0), &[0xff, 0x00]);
        assert_eq!(
            page.chunk_meta(0),
            ffi::RawSyncChunkMeta {
                chain_ver: 11,
                chunk_ver: 22,
                checksum: 0x1234_5678,
                uncommitted: true,
            }
        );
        assert!(!page.reached_upper_bound());
        let cursor = page.covered_end();
        drop(page);
        assert_eq!(cursor.kind, ffi::RawSyncChunkBoundaryKind::ChunkId);
        assert_eq!(cursor.chunk_id, &[0x00, 0xff]);
    }

    #[test]
    fn raw_sync_page_query_reports_errors_and_paginates() {
        const PAYLOAD: &[u8] = b"x";
        let dir = tempfile::tempdir().unwrap();
        let engine = Engine::open(&EngineConfig {
            path: dir.path().into(),
            create: true,
            prefix_len: 1,
            ..Default::default()
        })
        .unwrap();
        let begin = ffi::RawSyncChunkBoundary::from(&SyncChunkBoundary::Start);
        let end = ffi::RawSyncChunkBoundary::from(&SyncChunkBoundary::End);
        ::cxx::let_cxx_string!(error = "stale error");

        let invalid = engine.query_raw_sync_chunk_page(&[0x70], &begin, &end, 0, error.as_mut());
        assert!(!error.is_empty());
        assert_eq!(invalid.len(), 0);
        assert!(!invalid.reached_upper_bound());

        let invalid_boundary = ffi::RawSyncChunkBoundary {
            kind: ffi::RawSyncChunkBoundaryKind { repr: 42 },
            chunk_id: Vec::new(),
        };
        let invalid =
            engine.query_raw_sync_chunk_page(&[0x70], &invalid_boundary, &end, 1, error.as_mut());
        assert!(error.to_str().unwrap().contains("boundary kind"));
        assert!(!invalid.reached_upper_bound());

        for suffix in [0xff, 0x00] {
            engine
                .update(
                    &[0x70, suffix],
                    &mut UpdateReq {
                        inline_chunk: true,
                        data: PAYLOAD.as_ptr() as u64,
                        length: PAYLOAD.len() as u32,
                        without_checksum: true,
                        chain_ver: 4,
                        ..Default::default()
                    },
                )
                .unwrap();
        }
        let writing = engine
            .update_chunk(
                &[0x70, 0xff, 0x00],
                &mut UpdateReq {
                    inline_chunk: true,
                    data: PAYLOAD.as_ptr() as u64,
                    length: PAYLOAD.len() as u32,
                    without_checksum: true,
                    chain_ver: 5,
                    ..Default::default()
                },
            )
            .unwrap();
        engine
            .persist_chunks(&[&writing], false, &mut Default::default())
            .unwrap();

        let page = engine.query_raw_sync_chunk_page(&[0x70], &begin, &end, 1, error.as_mut());
        assert!(error.is_empty());
        assert_eq!(page.len(), 2);
        assert_eq!(page.chunk_id(0), &[0xff]);
        assert_eq!(page.chunk_meta(0).chain_ver, 4);
        assert!(!page.chunk_meta(0).uncommitted);
        assert_eq!(page.chunk_id(1), &[0xff, 0x00]);
        assert_eq!(page.chunk_meta(1).chain_ver, 5);
        assert!(page.chunk_meta(1).uncommitted);
        assert!(!page.reached_upper_bound());
        let cursor = page.covered_end();
        drop(page);

        let page = engine.query_raw_sync_chunk_page(&[0x70], &cursor, &end, 1, error.as_mut());
        assert!(error.is_empty());
        assert_eq!(page.len(), 1);
        assert_eq!(page.chunk_id(0), &[0x00]);
        assert!(page.reached_upper_bound());
        assert_eq!(page.covered_end(), end);

        let mut corrupt = RocksDB::new_write_batch();
        corrupt.put(MetaKey::chunk_meta_key(&[0x70, 0xff], 1), [0xff]);
        engine.meta_store.write(corrupt, false).unwrap();
        let page = engine.query_raw_sync_chunk_page(&[0x70], &begin, &end, 1, error.as_mut());
        assert!(error.to_str().unwrap().contains("SerializationError"));
        assert_eq!(page.len(), 0);
        assert!(!page.reached_upper_bound());
    }
}
