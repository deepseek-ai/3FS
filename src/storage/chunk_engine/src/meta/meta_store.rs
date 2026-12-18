use std::sync::atomic::{AtomicU64, Ordering};
use std::{cell::RefCell, collections::HashMap, ops::DerefMut};
use std::{cmp::Reverse, collections::BinaryHeap};

use super::super::*;
use super::MetaBatch;
use byteorder::{ByteOrder, LittleEndian};
use derse::{Deserialize, DownwardBytes, Serialize};

#[derive(Debug, Default, Clone)]
pub struct MetaStoreConfig {
    pub rocksdb: RocksDBConfig,
    pub prefix_len: usize,
}

/// Pending chunk ID, metadata, independently reserved positions, and remove flag.
pub type UncommittedChunkReservation = (Bytes, ChunkMeta, Vec<Position>, bool);

pub struct MetaStore {
    rocksdb: RocksDB,
    config: MetaStoreConfig,
    dirty_epoch: AtomicU64,
}

impl MetaStore {
    thread_local! {
        static BYTES: RefCell<DownwardBytes> = RefCell::new(DownwardBytes::with_capacity(Size::MB.into()));
    }

    pub fn open(config: &MetaStoreConfig) -> Result<Self> {
        let rocksdb = RocksDB::open::<MetaMergeOp>(&config.rocksdb)?;

        let mut this = MetaStore {
            rocksdb,
            config: config.clone(),
            dirty_epoch: AtomicU64::new(1),
        };

        this.upgrade_version()?;
        this.init_dirty_epoch()?;

        Ok(this)
    }

    /// Open a read-only store for offline inspection without upgrading it.
    ///
    /// This accepts V0..V3 and V6/V7 databases in read-only mode.
    /// Callers must decode keys according to [`MetaStore::get_version`]:
    /// V0..V3 metadata keys use the all-complemented codec
    /// (`MetaKey::parse_v3_chunk_meta_key`); V6/V7 use the mixed codec.
    /// On a legacy database, use the returned store only for inspection.
    pub fn open_for_inspection(config: &MetaStoreConfig) -> Result<Self> {
        if !config.rocksdb.read_only {
            return Err(Error::InvalidArg(
                "inspection requires a read-only metadata store".into(),
            ));
        }
        let rocksdb = RocksDB::open::<MetaMergeOp>(&config.rocksdb)?;
        let mut this = MetaStore {
            rocksdb,
            config: config.clone(),
            dirty_epoch: AtomicU64::new(1),
        };
        let version = this.get_version()?;
        if !Self::is_supported_version(version) {
            return Err(Error::MetaError(format!(
                "database version {version} is not supported for inspection"
            )));
        }
        this.validate_format_prefix_len(version)?;
        this.init_dirty_epoch()?;
        Ok(this)
    }

    /// Whether `version` stores metadata keys with the legacy V0..V3
    /// all-complemented chunk-ID codec.
    pub fn uses_v3_chunk_id_keys(version: u8) -> bool {
        version <= Self::V3_FRAGMENT_CHECKSUMS_BACKFILL
    }

    /// Number of point lookups and their total microseconds since this metadata DB's
    /// previous sample.
    pub fn take_rocksdb_db_get_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.rocksdb.take_db_get_count_micros()
    }

    /// Number of iterator seeks and their total microseconds since this metadata DB's
    /// previous sample.
    pub fn take_rocksdb_db_seek_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.rocksdb.take_db_seek_count_micros()
    }

    /// Block cache hit count since this metadata DB's previous sample.
    pub fn take_rocksdb_block_cache_hit_count(&self) -> u64 {
        self.rocksdb.take_block_cache_hit_count()
    }

    /// Block cache miss count since this metadata DB's previous sample.
    pub fn take_rocksdb_block_cache_miss_count(&self) -> u64 {
        self.rocksdb.take_block_cache_miss_count()
    }

    /// Write bytes since this metadata DB's previous sample.
    pub fn take_rocksdb_db_write_bytes(&self) -> u64 {
        self.rocksdb.take_db_write_bytes()
    }

    /// `DB::Write` count and microseconds since this metadata DB's previous sample.
    pub fn take_rocksdb_db_write_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.rocksdb.take_db_write_count_micros()
    }

    /// WAL fdatasync count and microseconds since this metadata DB's previous sample.
    pub fn take_rocksdb_wal_sync_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.rocksdb.take_wal_sync_count_micros()
    }

    /// Immutable memtables waiting to be flushed, current value.
    pub fn rocksdb_immutable_memtable_count(&self) -> u64 {
        self.rocksdb.immutable_memtable_count()
    }

    /// Flush write bytes since this metadata DB's previous flush sample.
    pub fn take_rocksdb_flush_write_bytes(&self) -> u64 {
        self.rocksdb.take_flush_write_bytes()
    }

    /// Files in level 0, current value.
    pub fn rocksdb_level0_file_count(&self) -> u64 {
        self.rocksdb.level0_file_count()
    }

    /// Compaction write bytes since this metadata DB's previous compaction sample.
    pub fn take_rocksdb_compaction_write_bytes(&self) -> u64 {
        self.rocksdb.take_compaction_write_bytes()
    }

    /// Write stall microseconds since this metadata DB's previous sample.
    pub fn take_rocksdb_stall_micros(&self) -> u64 {
        self.rocksdb.take_stall_micros()
    }

    pub fn set_rocksdb_stats_level(&self, rocksdb_stats_level: StatsLevel) {
        self.rocksdb.set_stats_level(rocksdb_stats_level)
    }

    pub fn get_chunk_meta(&self, chunk_id: &[u8]) -> Result<Option<ChunkMeta>> {
        let chunk_meta_key = MetaKey::chunk_meta_key(chunk_id, self.config.prefix_len);
        let value = self.rocksdb.get(chunk_meta_key)?;

        if let Some(value) = value {
            let mut meta = ChunkMeta::deserialize(value.as_ref()).map_err(|e| {
                Error::deserialize_err("ChunkMeta", "get_chunk_meta", value.as_ref(), e)
            })?;
            // Load access_timestamp and access_count from the separate prefix and take the max.
            let (access_ts, access_count) = self.get_access_timestamp(chunk_id)?;
            if access_ts > meta.access_timestamp {
                meta.access_timestamp = access_ts;
            }
            if access_count > meta.access_count {
                meta.access_count = access_count;
            }
            Ok(Some(meta))
        } else {
            Ok(None)
        }
    }

    pub(crate) fn validate_sync_chunk_page(
        &self,
        prefix: &[u8],
        begin: &SyncChunkBoundary,
        upper_bound: &SyncChunkBoundary,
        max_committed: u64,
    ) -> Result<()> {
        self.check_prefix(prefix)?;
        if max_committed == 0 {
            return Err(Error::InvalidArg("max_committed must be positive".into()));
        }
        if begin > upper_bound {
            return Err(Error::InvalidArg(
                "sync page begin must not follow upper_bound in scan order".into(),
            ));
        }
        Ok(())
    }

    /// Establish the committed read view while the caller holds the prefix's
    /// writing-list lock. Seeking here also covers iterators that acquire their
    /// implicit snapshot lazily on their first seek.
    pub(crate) fn sync_chunk_iterator(
        &self,
        prefix: &[u8],
        begin: &SyncChunkBoundary,
        max_committed: u64,
    ) -> Result<RocksDBIterator<'_>> {
        let mut chunk_id = Bytes::from(prefix);
        if let SyncChunkBoundary::ChunkId(id) = begin {
            chunk_id.extend_from_slice(id);
        }
        self.chunk_meta_iterator(&chunk_id, max_committed)
    }

    pub(crate) fn chunk_meta_iterator(
        &self,
        begin: &[u8],
        max_count: u64,
    ) -> Result<RocksDBIterator<'_>> {
        let mut it = self.iterator_with_max_count(max_count);
        it.seek(MetaKey::chunk_meta_key(begin, self.config.prefix_len))?;
        Ok(it)
    }

    /// Scan an already positioned committed view, projecting each record before
    /// retaining it. The next record after the limit supplies only the boundary;
    /// its metadata is left for the next page. No access metadata is read.
    pub(crate) fn query_sync_chunk_page_from_iterator(
        &self,
        it: &mut RocksDBIterator<'_>,
        prefix: &[u8],
        begin: &SyncChunkBoundary,
        upper_bound: &SyncChunkBoundary,
        max_committed: u64,
    ) -> Result<SyncChunkPage> {
        self.validate_sync_chunk_page(prefix, begin, upper_bound, max_committed)?;
        let mut page = SyncChunkPage {
            entries: Vec::new(),
            covered_end: upper_bound.clone(),
            reached_upper_bound: true,
        };
        if begin == upper_bound {
            it.status()?;
            return Ok(page);
        }

        let prefix_key = MetaKey::chunk_meta_key(prefix, self.config.prefix_len);
        let mut committed_count = 0;
        while it.valid() {
            let key = it
                .key()
                .ok_or_else(|| Error::MetaError("sync iterator has no key".into()))?;
            if !key.starts_with(prefix_key.as_ref()) {
                break;
            }
            let chunk_id = MetaKey::parse_chunk_meta_key(key, self.config.prefix_len);
            let id = Bytes::from(&chunk_id[prefix.len()..]);
            if let SyncChunkBoundary::ChunkId(upper_id) = upper_bound {
                if !compare_sync_chunk_ids(&id, upper_id).is_lt() {
                    break;
                }
            }
            if committed_count == max_committed {
                page.covered_end = SyncChunkBoundary::ChunkId(id);
                page.reached_upper_bound = false;
                break;
            }
            let value = it
                .value()
                .ok_or_else(|| Error::MetaError("sync iterator has no value".into()))?;
            let meta = ChunkMeta::deserialize(value).map_err(|e| {
                Error::deserialize_err("ChunkMeta", "query_sync_chunk_page", value, e)
            })?;
            page.entries.push((id, SyncChunkMeta::from(&meta)));
            committed_count += 1;
            it.next();
        }
        // An invalid iterator can mean an I/O/merge error as well as EOF.
        it.status()?;
        Ok(page)
    }

    /// Query logical IDs in [begin, end) within one namespace and encoding region.
    /// IDs whose first byte after the namespace is >= 0x80 are returned in
    /// ascending byte order; lower IDs retain the legacy scan order.
    /// An exclusive end exactly at namespace + [0x80] is valid for a legacy range.
    pub fn query_chunks(
        &self,
        begin: impl AsRef<[u8]>,
        end: impl AsRef<[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let mut it = self.iterator_with_max_count(max_count);
        self.query_chunks_from_iterator(&mut it, begin, end, max_count)
    }

    /// Query chunks across multiple ranges, ensuring snapshot consistency.
    /// A single iterator is reused for all range queries, so all queries are performed
    /// on the same snapshot to ensure true consistency.
    /// Ranges with `end == begin + [0]` use an exact-key seek on that iterator
    /// for any positive `max_count`, including for their access metadata.
    ///
    /// # Arguments
    /// * `ranges` - A slice of tuples, each containing (begin, end, max_count)
    ///
    /// # Returns
    /// A vector where each element corresponds to the query results for the respective
    /// input range.
    pub fn batch_query_chunks<'a>(
        &self,
        ranges: impl IntoIterator<Item = (&'a [u8], &'a [u8], u64)> + 'a,
    ) -> Result<Vec<Vec<(Bytes, ChunkMeta)>>> {
        let ranges: Vec<_> = ranges.into_iter().collect();
        // Validate the entire batch before reading metadata, even for zero limits.
        for (begin, end, _) in &ranges {
            self.query_range_is_ordered(begin, end)?;
        }
        let max_count = ranges.iter().map(|range| range.2).max().unwrap_or(0);
        let mut results = Vec::with_capacity(ranges.len());
        // Readahead serves individual seeks, so use the largest range's limit,
        // not their sum. Reuse one iterator to preserve the shared snapshot.
        let mut it = self.iterator_with_max_count(max_count);

        for (begin, end, max_count) in ranges {
            let chunks = self.query_chunks_from_iterator(&mut it, begin, end, max_count)?;
            results.push(chunks);
        }

        Ok(results)
    }

    /// Merge ordered namespace ranges without reading each source's full limit.
    /// Keep each iterator alive through the access-metadata merge so both reads
    /// use that source's snapshot. Independent sources have independent snapshots.
    pub(crate) fn merge_query_chunks(
        sources: &[(&MetaStore, &[u8])],
        begin: &[u8],
        end: &[u8],
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        for bound in [begin, end] {
            if !bound.first().is_some_and(|byte| *byte >= 0x80) {
                return Err(Error::InvalidArg(
                    "merge query bounds must exclude the namespace and start with a byte >= 0x80"
                        .into(),
                ));
            }
        }
        let prefix_len = sources
            .first()
            .map_or(0, |(store, _)| store.config.prefix_len);
        for (store, prefix) in sources {
            store.check_prefix(prefix)?;
            if store.config.prefix_len != prefix_len {
                return Err(Error::InvalidArg(
                    "merge query sources must have the same prefix_len".into(),
                ));
            }
        }
        if max_count == 0 || begin >= end || sources.is_empty() {
            return Ok(Vec::new());
        }

        // Store only keys in the heap. In particular, a losing head's metadata
        // need not be decoded (or have its access metadata fetched).
        let head = |it: &RocksDBIterator, end_key: &MetaKey, source: usize| {
            it.status()?;
            Ok(match it.key() {
                Some(key) if key < end_key.as_ref() => {
                    let id = MetaKey::parse_chunk_meta_key(key, prefix_len);
                    Some(Reverse((Bytes::from(&id[prefix_len..]), source)))
                }
                _ => None,
            })
        };
        let mut cursors = Vec::with_capacity(sources.len());
        let mut heads = Vec::with_capacity(sources.len());
        for (source, (store, prefix)) in sources.iter().enumerate() {
            let mut begin_id = Bytes::from(*prefix);
            begin_id.extend_from_slice(begin);
            let mut end_id = Bytes::from(*prefix);
            end_id.extend_from_slice(end);
            let end_key = MetaKey::chunk_meta_key(&end_id, prefix_len);
            // The global limit does not predict this source's contribution.
            // Retain automatic readahead instead of 4 MiB per disk for large limits.
            let mut it = store.iterator_with_max_count(max_count.min(4096));
            it.seek(MetaKey::chunk_meta_key(&begin_id, prefix_len))?;
            if let Some(entry) = head(&it, &end_key, source)? {
                heads.push(entry);
            }
            cursors.push((it, end_key, Vec::new()));
        }

        // Equal suffixes are retained and resolved by input source order, never
        // by namespace bytes. Track output order without cloning ChunkMeta.
        let mut heap = BinaryHeap::from(heads);
        let mut order = Vec::with_capacity(max_count.min(4096) as usize);
        let point_query = end.strip_suffix(&[0]) == Some(begin);
        while let Some(Reverse((_, source))) = heap.pop() {
            let (it, end_key, chunks) = &mut cursors[source];
            let chunk_id = MetaKey::parse_chunk_meta_key(it.key().unwrap(), prefix_len);
            let value = it.value().unwrap();
            let meta = ChunkMeta::deserialize(value)
                .map_err(|e| Error::deserialize_err("ChunkMeta", "merge_query_chunks", value, e))?;
            chunks.push((chunk_id, meta));
            order.push(source);
            if order.len() as u64 == max_count {
                break;
            }
            // An exact range has at most one match per source. Do not advance
            // into a neighboring key just to discover that it is out of range.
            if point_query {
                continue;
            }
            it.next();
            if let Some(entry) = head(it, end_key, source)? {
                heap.push(entry);
            }
        }

        let mut selected = Vec::with_capacity(sources.len());
        for ((store, _), (mut it, _, chunks)) in sources.iter().zip(cursors) {
            selected.push(store.load_access_timestamps(chunks, &mut it)?.into_iter());
        }
        Ok(order
            .into_iter()
            .map(|source| selected[source].next().unwrap())
            .collect())
    }

    fn query_range_is_ordered(&self, begin: &[u8], end: &[u8]) -> Result<bool> {
        let n = self.config.prefix_len;
        if begin.len() < n || end.len() < n {
            return Err(Error::InvalidArg(
                "query bounds are shorter than prefix_len".into(),
            ));
        }
        if begin[..n] != end[..n] {
            return Err(Error::InvalidArg("query range crosses namespaces".into()));
        }
        if begin >= end {
            return Ok(false);
        }
        let ordered = begin.get(n).is_some_and(|byte| *byte >= 0x80);
        if !ordered
            && end.get(n).is_some_and(|byte| *byte >= 0x80)
            && !(end.len() == n + 1 && end[n] == 0x80)
        {
            return Err(Error::InvalidArg(
                "query range crosses chunk ID encoding regions".into(),
            ));
        }
        Ok(ordered)
    }

    pub fn query_chunks_from_iterator(
        &self,
        it: &mut RocksDBIterator,
        begin: impl AsRef<[u8]>,
        end: impl AsRef<[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let begin = begin.as_ref();
        let end = end.as_ref();
        let ordered = self.query_range_is_ordered(begin, end)?;
        if max_count == 0 || begin >= end {
            return Ok(Vec::new());
        }
        // Chunk IDs have variable length: appending one zero byte is the
        // immediate lexicographic successor, so [begin, end) contains only begin.
        if end.strip_suffix(&[0]) == Some(begin) {
            let key = MetaKey::chunk_meta_key(begin, self.config.prefix_len);
            it.seek(&key)?;
            if it.key() != Some(key.as_ref()) {
                return Ok(Vec::new());
            }
            let value = it.value().unwrap();
            let meta = ChunkMeta::deserialize(value).map_err(|e| {
                Error::deserialize_err("ChunkMeta", "query_chunks_from_iterator", value, e)
            })?;
            // Keep both reads on the batch's iterator snapshot. Do not advance
            // into a neighboring record after reading the exact match.
            return self.load_access_timestamps(vec![(Bytes::from(begin), meta)], it);
        }

        if ordered {
            let begin_key = MetaKey::chunk_meta_key(begin, self.config.prefix_len);
            let end_key = MetaKey::chunk_meta_key(end, self.config.prefix_len);
            it.seek(&begin_key)?;
            let chunks = self.scan_chunk_metadata(it, max_count, |key| key < end_key.as_ref())?;
            return self.load_access_timestamps(chunks, it);
        }

        let n = self.config.prefix_len;
        if end.len() == n + 1 && end[n] == 0x80 {
            // The logical split point encodes to the START of the ordered region.
            // Seek the physical legacy region instead, without visiting ordered IDs.
            let mut legacy_start = Vec::from(&end[..n]);
            legacy_start.push(0x7f);
            it.seek(MetaKey::chunk_meta_key(&legacy_start, n))?;
        } else {
            let mut corrected_end = Vec::from(end);
            corrected_end.extend_from_slice(&[0u8; 16]);
            it.seek(MetaKey::chunk_meta_key(&corrected_end, n))?;
        }

        loop {
            if !it.valid() {
                it.status()?;
                break;
            }

            if it.key().unwrap()[0] != MetaKey::CHUNK_META_KEY_PREFIX {
                break;
            }

            let chunk_id = MetaKey::parse_chunk_meta_key(it.key().unwrap(), self.config.prefix_len);
            if chunk_id.as_ref() >= end {
                it.next(); // [begin, end)
            } else {
                break;
            }
        }

        let chunks = self.query_chunks_from_iterator_impl(it, begin, max_count)?;
        self.load_access_timestamps(chunks, it)
    }

    pub fn query_chunks_by_prefix_from_iterator(
        &self,
        it: &mut RocksDBIterator,
        prefix: impl AsRef<[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        if max_count == 0 {
            return Ok(Vec::new());
        }
        let prefix_key = MetaKey::chunk_meta_key(prefix.as_ref(), self.config.prefix_len);
        it.seek(&prefix_key)?;
        let chunks =
            self.scan_chunk_metadata(it, max_count, |key| key.starts_with(prefix_key.as_ref()))?;
        self.load_access_timestamps(chunks, it)
    }

    /// Return chunk IDs in encoded key order, starting at the inclusive encoded key `start`.
    pub(crate) fn query_chunk_ids_by_prefix_from_iterator(
        &self,
        it: &mut RocksDBIterator,
        prefix: &[u8],
        start: &[u8],
        max_count: u64,
    ) -> Result<Vec<Bytes>> {
        if max_count == 0 {
            return Ok(Vec::new());
        }
        let prefix_key = MetaKey::chunk_meta_key(prefix, self.config.prefix_len);
        it.seek(start.max(prefix_key.as_ref()))?;
        let mut ids = Vec::with_capacity(max_count.min(4096) as usize);
        for _ in 0..max_count {
            let Some(key) = it.key() else {
                break;
            };
            if !key.starts_with(prefix_key.as_ref()) {
                break;
            }
            ids.push(MetaKey::parse_chunk_meta_key(key, self.config.prefix_len));
            it.next();
        }
        it.status()?;
        Ok(ids)
    }

    /// Read an encoded interval. Both callers constrain the keys to family 1;
    /// preserve this order for the access-metadata merge on the same iterator.
    fn scan_chunk_metadata(
        &self,
        it: &mut RocksDBIterator,
        max_count: u64,
        contains: impl Fn(&[u8]) -> bool,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let mut out = Vec::with_capacity(max_count.min(4096) as usize);
        for _ in 0..max_count {
            if !it.valid() {
                break;
            }
            let key = it.key().unwrap();
            if !contains(key) {
                break;
            }
            let chunk_id = MetaKey::parse_chunk_meta_key(key, self.config.prefix_len);
            let value = it.value().unwrap();
            let meta = ChunkMeta::deserialize(value).map_err(|e| {
                Error::deserialize_err("ChunkMeta", "scan_chunk_metadata", value, e)
            })?;
            out.push((chunk_id, meta));
            it.next();
        }
        it.status()?;
        Ok(out)
    }

    fn query_chunks_from_iterator_impl(
        &self,
        it: &mut RocksDBIterator,
        begin: impl AsRef<[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        let mut out = Vec::<(Bytes, ChunkMeta)>::with_capacity(max_count.min(4096) as usize);

        for _ in 0..max_count {
            if !it.valid() {
                it.status()?;
                break;
            }

            if it.key().unwrap()[0] != MetaKey::CHUNK_META_KEY_PREFIX {
                break;
            }

            let chunk_id = MetaKey::parse_chunk_meta_key(it.key().unwrap(), self.config.prefix_len);
            if begin.as_ref() <= chunk_id.as_ref() {
                let chunk_meta = ChunkMeta::deserialize(it.value().unwrap()).map_err(|e| {
                    Error::deserialize_err(
                        "ChunkMeta",
                        "query_chunks_from_iterator_impl",
                        it.value().unwrap(),
                        e,
                    )
                })?;
                out.push((chunk_id, chunk_meta))
            } else {
                break;
            }

            it.next();
        }
        it.status()?;

        Ok(out)
    }

    /// Load access_timestamps from the separate prefix for a batch of chunks using a
    /// two-pointer approach with an iterator over ACCESS_TIMESTAMP_KEY_PREFIX.
    /// Both CHUNK_META_KEY_PREFIX and ACCESS_TIMESTAMP_KEY_PREFIX use the same ID
    /// encoding for chunk IDs, so entries appear in the same order under both prefixes.
    /// The chunks slice must be ordered by the same key ordering as returned by
    /// `query_chunks_from_iterator_impl` (i.e., by encoded key order).
    fn load_access_timestamps(
        &self,
        mut chunks: Vec<(Bytes, ChunkMeta)>,
        it: &mut RocksDBIterator,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        self.merge_access_timestamps(chunks.iter_mut(), it)?;
        Ok(chunks)
    }

    pub(crate) fn merge_access_timestamps<'a>(
        &self,
        chunks: impl Iterator<Item = &'a mut (Bytes, ChunkMeta)>,
        it: &mut RocksDBIterator,
    ) -> Result<()> {
        let mut chunks = chunks.peekable();
        let Some((first_id, _)) = chunks.peek() else {
            return Ok(());
        };
        let access_ts_key = MetaKey::access_timestamp_key(first_id, self.config.prefix_len);
        it.seek(&access_ts_key)?;

        for (chunk_id, meta) in chunks {
            let target_key = MetaKey::access_timestamp_key(chunk_id, self.config.prefix_len);
            // Advance the iterator until we reach or pass the target key.
            loop {
                if !it.valid() {
                    it.status()?;
                    break;
                }

                let key = it.key().unwrap();
                let value = it.value().unwrap();
                if key == target_key.as_ref() {
                    // Check if the iterator points exactly at the target key.
                    // New format: 12 bytes (access_timestamp u64 + access_count u32).
                    // Old format: 8 bytes (access_timestamp only, access_count = 0).
                    // Other lengths: skip (corrupted data).
                    if value.len() == std::mem::size_of::<u64>() + std::mem::size_of::<u32>() {
                        let access_ts = AccessTimestamp::from(LittleEndian::read_u64(&value[..8]));
                        let access_count = LittleEndian::read_u32(&value[8..12]);
                        if access_ts > meta.access_timestamp {
                            meta.access_timestamp = access_ts;
                        }
                        if access_count > meta.access_count {
                            meta.access_count = access_count;
                        }
                    }
                    break;
                } else if key > target_key.as_ref() {
                    break;
                }
                it.next();
            }
        }
        Ok(())
    }

    /// Query chunks within a time range using the TIMESTAMP_KEY_PREFIX index.
    ///
    /// **Note:** The returned `access_timestamp` values come only from the
    /// serialized `ChunkMeta` stored alongside the timestamp index.  The
    /// separate ACCESS_TIMESTAMP_KEY_PREFIX entries (written by `batch_get`
    /// when `update_primary_ts` / `update_secondary_ts` is set) are **not** merged
    /// here, because the timestamp index has a different key ordering that
    /// prevents efficient two-pointer traversal.  If up-to-date
    /// `access_timestamp` values are needed, use `get_chunk_meta` or
    /// `query_chunks` instead.
    pub fn query_chunks_by_timestamp(
        &self,
        prefix: &[u8],
        begin: u64,
        end: u64,
        last_chunk_id: Option<&[u8]>,
        max_count: u64,
    ) -> Result<Vec<(Bytes, ChunkMeta)>> {
        if max_count == 0 {
            return Ok(Vec::new());
        }
        let mut it = self.iterator_with_max_count(max_count);
        let mut out = Vec::with_capacity(max_count.min(4096) as usize);

        let mut begin_key = MetaKey::timestamp_key_filter(prefix, begin);
        begin_key.timestamp_key_extend_last_chunk_id(last_chunk_id, self.config.prefix_len);
        it.seek(&begin_key)?;

        for _ in 0..max_count {
            if !it.valid() {
                it.status()?;
                break;
            }

            let key = it.key().unwrap();
            if key[0] != MetaKey::TIMESTAMP_KEY_PREFIX {
                break;
            }
            if key.len() <= prefix.len() || &key[1..1 + self.config.prefix_len] != prefix {
                break;
            }

            let (timestamp, chunk_id) = MetaKey::parse_timestamp_key(key, self.config.prefix_len)?;
            if timestamp < end {
                let chunk_meta = ChunkMeta::deserialize(it.value().unwrap()).map_err(|e| {
                    Error::deserialize_err(
                        "ChunkMeta",
                        "query_chunks_by_timestamp",
                        it.value().unwrap(),
                        e,
                    )
                })?;
                out.push((chunk_id, chunk_meta))
            } else {
                break;
            }

            it.next();
        }
        it.status()?;

        Ok(out)
    }

    #[inline(always)]
    pub fn write(&self, write_batch: WriteBatch, sync: bool) -> Result<()> {
        self.rocksdb.write(write_batch, sync)
    }

    pub fn add_chunk(&self, chunk_id: &[u8], chunk_meta: &ChunkMeta, sync: bool) -> Result<()> {
        let mut batch = MetaBatch::new();
        self.add_chunk_mut(chunk_id, chunk_meta, &mut batch)?;
        self.write(batch.finish(), sync)
    }

    pub(crate) fn add_chunk_mut(
        &self,
        chunk_id: &[u8],
        chunk_meta: &ChunkMeta,
        batch: &mut MetaBatch,
    ) -> Result<()> {
        self.check_chunk_id(chunk_id)?;
        if !chunk_meta.additional_positions.is_empty() {
            chunk_meta.validate_positions()?;
        }

        // 1. add chunk meta with timestamp.
        let chunk_meta_key = MetaKey::chunk_meta_key(chunk_id, self.config.prefix_len);
        let timestamp_key =
            MetaKey::timestamp_key(chunk_meta.timestamp, chunk_id, self.config.prefix_len);
        Self::with_tls_bytes(|bytes| {
            chunk_meta
                .serialize_to(bytes)
                .map_err(|e| Error::serialize_err("ChunkMeta", "add_chunk_mut", e))?;
            batch.put(chunk_meta_key, &bytes[..]);
            // only non-inline chunks record timestamps.
            if !chunk_meta.is_inline() {
                batch.put(timestamp_key, &bytes[..]);
            }
            Ok(())
        })?;

        // 2. acquire every physical extent.
        for pos in chunk_meta.positions() {
            self.acquire_pos(chunk_id, pos, batch)?;
        }

        // 3. remove writing chunk log.
        self.remove_writing_chunk_mut(chunk_id, batch.as_write_batch_mut());

        Ok(())
    }

    /// Commit a metadata replacement and remove its pending WAL in the same batch.
    pub fn move_chunk(
        &self,
        chunk_id: &[u8],
        old_meta: &ChunkMeta,
        new_meta: &ChunkMeta,
        sync: bool,
    ) -> Result<()> {
        let mut batch = MetaBatch::new();
        self.move_chunk_mut(chunk_id, old_meta, new_meta, true, &mut batch)?;
        self.write(batch.finish(), sync)
    }

    /// Update chunk metadata and its position. Only logical version commits
    /// (`commit = true`) consume the pending WAL; physical relocation preserves it.
    pub(crate) fn move_chunk_mut(
        &self,
        chunk_id: &[u8],
        old_meta: &ChunkMeta,
        new_meta: &ChunkMeta,
        commit: bool,
        batch: &mut MetaBatch,
    ) -> Result<()> {
        self.check_chunk_id(chunk_id)?;
        if !new_meta.additional_positions.is_empty() {
            new_meta.validate_positions()?;
        }

        // 1. remove old timestamp->chunk map.
        let timestamp_key =
            MetaKey::timestamp_key(old_meta.timestamp, chunk_id, self.config.prefix_len);
        batch.delete(timestamp_key);

        // 2. change chunk meta and timestamp.
        let chunk_meta_key = MetaKey::chunk_meta_key(chunk_id, self.config.prefix_len);
        let timestamp_key =
            MetaKey::timestamp_key(new_meta.timestamp, chunk_id, self.config.prefix_len);
        Self::with_tls_bytes(|bytes| {
            new_meta
                .serialize_to(bytes)
                .map_err(|e| Error::serialize_err("ChunkMeta", "move_chunk_mut", e))?;
            batch.put(chunk_meta_key, bytes.as_slice());
            // only non-inline chunks record timestamps.
            if !new_meta.is_inline() {
                batch.put(timestamp_key, bytes.as_slice());
            }
            Ok(())
        })?;

        // 3. Preserve shared extents. An append only acquires its new tail;
        // relocation and replacement release extents absent from the new layout.
        for pos in old_meta.positions_missing_from(Some(new_meta)) {
            self.release_pos(chunk_id, pos, batch)?;
        }
        for pos in new_meta.positions_missing_from(Some(old_meta)) {
            self.acquire_pos(chunk_id, pos, batch)?;
        }

        // 4. Only a logical commit finishes the pending write. A relocation can
        // race with persist, so it must leave the WAL untouched in either order.
        if commit {
            self.remove_writing_chunk_mut(chunk_id, batch.as_write_batch_mut());
        }

        Ok(())
    }

    pub fn remove(&self, chunk_id: &[u8], chunk_meta: &ChunkMeta, sync: bool) -> Result<()> {
        let mut batch = MetaBatch::new();
        self.remove_mut(chunk_id, chunk_meta, &mut batch)?;
        self.write(batch.finish(), sync)
    }

    pub(crate) fn remove_mut(
        &self,
        chunk_id: &[u8],
        chunk_meta: &ChunkMeta,
        batch: &mut MetaBatch,
    ) -> Result<()> {
        self.check_chunk_id(chunk_id)?;

        // 1. delete chunk meta.
        let chunk_meta_key = MetaKey::chunk_meta_key(chunk_id, self.config.prefix_len);
        batch.delete(chunk_meta_key);

        // 2. release every physical extent.
        for pos in chunk_meta.positions() {
            self.release_pos(chunk_id, pos, batch)?;
        }

        // 3. delete timestamp->chunk map.
        let timestamp_key =
            MetaKey::timestamp_key(chunk_meta.timestamp, chunk_id, self.config.prefix_len);
        batch.delete(timestamp_key);

        // 4. remove writing chunk log.
        self.remove_writing_chunk_mut(chunk_id, batch.as_write_batch_mut());

        // 5. delete access_timestamp.
        let access_ts_key = MetaKey::access_timestamp_key(chunk_id, self.config.prefix_len);
        batch.delete(access_ts_key);

        Ok(())
    }

    pub fn allocate_group(&self, group_id: GroupId) -> Result<()> {
        let group_bits_key = MetaKey::group_bits_key(group_id);
        self.rocksdb
            .put(group_bits_key, GroupState::empty().as_bytes(), true)
    }

    pub fn remove_group(&self, group_id: GroupId) -> Result<()> {
        let group_bits_key = MetaKey::group_bits_key(group_id);
        self.rocksdb.delete(group_bits_key, true)
    }

    /// Read the access_timestamp and access_count from the separate prefix for a given chunk.
    /// Returns `(AccessTimestamp::default(), 0)` if no entry exists.
    ///
    /// Value format (current): 12 bytes = access_timestamp(u64 LE) + access_count(u32 LE).
    /// Old format: 8 bytes = access_timestamp(u64 LE) only, access_count defaults to 0.
    pub fn get_access_timestamp(&self, chunk_id: &[u8]) -> Result<(AccessTimestamp, u32)> {
        let key = MetaKey::access_timestamp_key(chunk_id, self.config.prefix_len);
        match self.rocksdb.get(key)? {
            // New format: 12 bytes (access_timestamp u64 LE + access_count u32 LE).
            Some(value)
                if value.len() == std::mem::size_of::<u64>() + std::mem::size_of::<u32>() =>
            {
                let ts = AccessTimestamp::from(LittleEndian::read_u64(&value.as_ref()[..8]));
                let count = LittleEndian::read_u32(&value.as_ref()[8..12]);
                Ok((ts, count))
            }
            _ => Ok((AccessTimestamp::default(), 0)),
        }
    }

    /// Write the access_timestamp and access_count to the separate prefix for a given chunk.
    pub fn update_access_timestamp_mut(
        &self,
        chunk_id: &[u8],
        old_access_timestamp: AccessTimestamp,
        new_access_timestamp: AccessTimestamp,
        new_access_count: u32,
        write_batch: &mut WriteBatch,
    ) {
        let _ = old_access_timestamp;
        let key = MetaKey::access_timestamp_key(chunk_id, self.config.prefix_len);
        let mut buf = [0u8; 12];
        LittleEndian::write_u64(&mut buf[..8], new_access_timestamp.as_u64());
        LittleEndian::write_u32(&mut buf[8..12], new_access_count);
        write_batch.put(key, buf);
    }

    pub fn iterator(&self) -> RocksDBIterator<'_> {
        self.rocksdb.new_iterator()
    }

    /// Hint the expected scan count without limiting iteration or its snapshot.
    pub fn iterator_with_max_count(&self, max_count: u64) -> RocksDBIterator<'_> {
        self.rocksdb.new_iterator_with_max_count(max_count)
    }

    fn acquire_pos(&self, chunk_id: &[u8], pos: Position, batch: &mut MetaBatch) -> Result<()> {
        if !pos.is_null() {
            // 1. add pos->chunk map.
            let pos_to_chunk_key = MetaKey::pos_to_chunk_key(pos);
            batch.put(pos_to_chunk_key, chunk_id);

            // 2. update group bits.
            let group_bits_key = MetaKey::group_bits_key(pos.group_id());
            Self::with_tls_bytes(|bytes| {
                MergeState::acquire(pos.index())
                    .serialize_to(bytes)
                    .map_err(|e| Error::serialize_err("MergeState", "acquire_pos", e))?;
                batch.merge(group_bits_key, &bytes[..]);
                Ok(())
            })?;

            // 3. record used-size delta; the batch folds it into one operand per
            // namespace and flushes when finished.
            batch.add_used_size(
                &chunk_id[..self.config.prefix_len],
                pos.chunk_size().0 as i64,
            );
        }

        Ok(())
    }

    fn release_pos(&self, chunk_id: &[u8], pos: Position, batch: &mut MetaBatch) -> Result<()> {
        if !pos.is_null() {
            // 1. delete pos->chunk map.
            let pos_to_chunk_key = MetaKey::pos_to_chunk_key(pos);
            batch.delete(pos_to_chunk_key);

            // 2. release position.
            let group_bits_key = MetaKey::group_bits_key(pos.group_id());
            Self::with_tls_bytes(|bytes| {
                MergeState::release(pos.index())
                    .serialize_to(bytes)
                    .map_err(|e| Error::serialize_err("MergeState", "release_pos", e))?;
                batch.merge(group_bits_key, &bytes[..]);
                Ok(())
            })?;

            // 3. record used-size delta; the batch folds it into one operand per
            // namespace and flushes when finished.
            batch.add_used_size(
                &chunk_id[..self.config.prefix_len],
                -(pos.chunk_size().0 as i64),
            );
        }
        Ok(())
    }

    pub fn persist_writing_chunk_mut(
        &self,
        chunk_id: &[u8],
        chunk_meta: &ChunkMeta,
        is_remove: bool,
        write_batch: &mut WriteBatch,
    ) -> Result<()> {
        if !chunk_meta.additional_positions.is_empty() {
            chunk_meta.validate_positions()?;
        }
        let chunk_meta_key = MetaKey::writing_chunk_key(chunk_id);
        Self::with_tls_bytes(|bytes| {
            (chunk_meta, is_remove).serialize_to(bytes).map_err(|e| {
                Error::serialize_err("(ChunkMeta,bool)", "add_writing_chunk_mut", e)
            })?;
            write_batch.put(chunk_meta_key, &bytes[..]);
            Ok(())
        })
    }

    pub fn remove_writing_chunk(&self, chunk_id: &[u8], sync: bool) -> Result<()> {
        let chunk_meta_key = MetaKey::writing_chunk_key(chunk_id);
        self.rocksdb.delete(chunk_meta_key, sync)
    }

    pub fn remove_writing_chunk_mut(&self, chunk_id: &[u8], write_batch: &mut WriteBatch) {
        write_batch.delete(MetaKey::writing_chunk_key(chunk_id));
    }

    /// Temporarily publish only pending extents absent from committed metadata.
    /// The returned position list lets recovery retain each such reservation
    /// without treating shared committed extents as independent allocations.
    pub fn occupy_uncommitted_positions(&mut self) -> Result<Vec<UncommittedChunkReservation>> {
        let mut prefix_len = 0;
        std::mem::swap(&mut self.config.prefix_len, &mut prefix_len);
        let list = self.query_uncommitted_chunks(&[]);
        std::mem::swap(&mut self.config.prefix_len, &mut prefix_len);
        let list = list?;

        let mut uncommitted_chunks = vec![];
        let mut write_batch = RocksDB::new_write_batch();
        let mut pending_owners = HashMap::<Position, Bytes>::new();
        let mut count = 0;
        for (chunk_id, writing_meta, is_remove) in list {
            if !writing_meta.additional_positions.is_empty() {
                writing_meta.validate_positions()?;
            }
            let committed_meta = self.get_chunk_meta(&chunk_id)?;
            let mut occupied = Vec::new();
            for pos in writing_meta.positions_missing_from(committed_meta.as_ref()) {
                // Validate the entire batch before publishing any temporary mappings.
                if let Some(owner) = pending_owners.get(&pos) {
                    return Err(Error::MetaError(format!(
                        "uncommitted position owner conflict: pos {pos:?}, chunk_id {chunk_id:?}, owner {owner:?}"
                    )));
                }
                let pos_to_chunk_key = MetaKey::pos_to_chunk_key(pos);
                match self.rocksdb.get(&pos_to_chunk_key)? {
                    Some(owner) if owner.as_ref() != chunk_id.as_ref() => {
                        return Err(Error::MetaError(format!(
                            "uncommitted position owner conflict: pos {pos:?}, chunk_id {chunk_id:?}, owner {:?}",
                            owner.as_ref()
                        )));
                    }
                    // Recovery may have stopped after installing this temporary mapping.
                    Some(_) => {}
                    None => {
                        if let Some(bits) =
                            self.rocksdb.get(MetaKey::group_bits_key(pos.group_id()))?
                        {
                            if GroupState::from(bits.as_ref())?.check(pos.index()) {
                                return Err(Error::MetaError(format!(
                                    "uncommitted position has no owner but is occupied: pos {pos:?}, chunk_id {chunk_id:?}"
                                )));
                            }
                        }
                    }
                }
                pending_owners.insert(pos, chunk_id.clone());
                occupied.push(pos);
                count += 1;
                write_batch.put(pos_to_chunk_key, &chunk_id);
                let group_bits_key = MetaKey::group_bits_key(pos.group_id());
                Self::with_tls_bytes(|bytes| {
                    MergeState::acquire(pos.index())
                        .serialize_to(bytes)
                        .map_err(|e| {
                            Error::serialize_err("MergeState", "occupy_uncommitted_positions", e)
                        })?;
                    write_batch.merge(group_bits_key, &bytes[..]);
                    Ok(())
                })?;
            }
            uncommitted_chunks.push((chunk_id, writing_meta, occupied, is_remove));
        }
        if !uncommitted_chunks.is_empty() {
            self.write(write_batch, true)?;
            tracing::info!("occupy {} positions for writing chunks", count);
        }
        Ok(uncommitted_chunks)
    }

    pub fn vacate_uncommitted_positions(
        &self,
        uncommitted_chunks: Vec<UncommittedChunkReservation>,
    ) -> Result<()> {
        let mut write_batch = RocksDB::new_write_batch();
        let mut count = 0;
        for (_, _, occupied, _) in uncommitted_chunks {
            for pos in occupied {
                count += 1;
                write_batch.delete(MetaKey::pos_to_chunk_key(pos));
                let group_bits_key = MetaKey::group_bits_key(pos.group_id());
                Self::with_tls_bytes(|bytes| {
                    MergeState::release(pos.index())
                        .serialize_to(bytes)
                        .map_err(|e| {
                            Error::serialize_err("MergeState", "vacate_uncommitted_positions", e)
                        })?;
                    write_batch.merge(group_bits_key, &bytes[..]);
                    Ok(())
                })?;
            }
        }
        self.write(write_batch, true)?;
        tracing::info!("vacate {} positions for writing chunks", count);
        Ok(())
    }

    fn query_uncommitted_chunks(&self, prefix: &[u8]) -> Result<Vec<(Bytes, ChunkMeta, bool)>> {
        self.check_prefix(prefix)?;

        let mut it = self.iterator();
        let mut out = Vec::<(Bytes, ChunkMeta, bool)>::with_capacity(4096);

        let end_key = MetaKey::writing_chunk_key(prefix);
        it.seek(&end_key)?;

        if it.key() == Some(end_key.as_ref()) {
            it.next(); // [begin, end)
        }

        loop {
            if !it.valid() {
                it.status()?;
                break;
            }

            if it.key().unwrap()[0] != MetaKey::WRITING_CHUNK_KEY_PREFIX {
                break;
            }

            let chunk_id = MetaKey::parse_writing_chunk_key(it.key().unwrap())?;
            if prefix <= chunk_id.as_ref() {
                let mut buf = it.value().unwrap();
                let chunk_meta = ChunkMeta::deserialize_from(&mut buf).map_err(|e| {
                    Error::deserialize_err("ChunkMeta", "query_uncommitted_chunks", buf, e)
                })?;
                let is_remove = if buf.is_empty() {
                    false
                } else {
                    bool::deserialize_from(&mut buf).map_err(|e| {
                        Error::deserialize_err("bool", "query_uncommitted_chunks", buf, e)
                    })?
                };
                out.push((chunk_id, chunk_meta, is_remove))
            } else {
                break;
            }

            it.next();
        }
        it.status()?;

        Ok(out)
    }

    fn check_chunk_id(&self, chunk_id: &[u8]) -> Result<()> {
        let prefix_len = self.config.prefix_len;
        if chunk_id.len() < prefix_len {
            return Err(Error::InvalidArg(format!(
                "chunk_id.len() < prefix len: {chunk_id:?}, {prefix_len}"
            )));
        }
        Ok(())
    }

    pub(crate) fn check_prefix(&self, prefix: &[u8]) -> Result<()> {
        let prefix_len = self.config.prefix_len;
        if prefix.len() != prefix_len {
            return Err(Error::InvalidArg(format!(
                "prefix.len() != prefix len: {prefix:?}, {prefix_len}"
            )));
        }
        Ok(())
    }

    pub fn query_used_size(&self, prefix: &[u8]) -> Result<u64> {
        self.check_prefix(prefix)?;

        let used_size_key = MetaKey::used_size_key(prefix);
        let value = self.rocksdb.get(used_size_key)?;
        if let Some(size) = value {
            if size.len() != std::mem::size_of::<u64>() {
                Err(Error::InvalidArg(format!(
                    "invalid size length: {:?}",
                    size.as_ref()
                )))
            } else {
                Ok(LittleEndian::read_u64(size.as_ref()))
            }
        } else {
            Ok(0)
        }
    }

    fn with_tls_bytes<F, R>(f: F) -> R
    where
        F: FnOnce(&mut DownwardBytes) -> R,
    {
        Self::BYTES.with(|v| {
            let mut bytes = v.borrow_mut();
            let result = f(bytes.deref_mut());
            bytes.clear_and_shrink_to(Size::MB.into());
            result
        })
    }

    /// The namespace length determines the byte at which V6 chooses its codec.
    /// Validate it before any migration, recovery, or metadata decoding.
    fn validate_format_prefix_len(&self, version: u8) -> Result<()> {
        u32::try_from(self.config.prefix_len)
            .map_err(|_| Error::InvalidArg("prefix_len does not fit in u32".into()))?;
        let stored_len = match self.rocksdb.get(MetaKey::used_size_prefix_len_key())? {
            Some(value) => {
                if value.len() != std::mem::size_of::<u32>() {
                    return Err(Error::InvalidArg(format!(
                        "invalid used size prefix length: {:?}",
                        value.as_ref()
                    )));
                }
                Some(LittleEndian::read_u32(value.as_ref()) as usize)
            }
            None => None,
        };
        match stored_len {
            Some(len) if len != self.config.prefix_len => Err(Error::InvalidArg(format!(
                "prefix_len is fixed: stored {len}, requested {}",
                self.config.prefix_len
            ))),
            Some(_) => Ok(()),
            None if version >= Self::V6_MIXED_CHUNK_ID_KEYS => Err(Error::MetaError(
                "versioned metadata is missing its fixed prefix_len".into(),
            )),
            None => {
                // Legacy stores with prefix_len=0 omitted this key. Only a
                // genuinely empty DB may initialize a different prefix length.
                let mut it = self.iterator();
                it.seek([])?;
                if it.valid() && self.config.prefix_len != 0 {
                    Err(Error::InvalidArg(format!(
                        "legacy prefix_len is 0, requested {}",
                        self.config.prefix_len
                    )))
                } else {
                    Ok(())
                }
            }
        }
    }

    pub const V1_FIX_TIMESTAMP: u8 = 1;
    pub const V2_TIMESTAMP_WITH_META: u8 = 2;
    pub const V3_FRAGMENT_CHECKSUMS_BACKFILL: u8 = 3;
    pub const V6_MIXED_CHUNK_ID_KEYS: u8 = 6;
    pub const V7_MULTI_EXTENT_CHUNKS: u8 = 7;
    pub const LATEST_VERSION: u8 = Self::V7_MULTI_EXTENT_CHUNKS;

    fn is_supported_version(version: u8) -> bool {
        Self::uses_v3_chunk_id_keys(version)
            || matches!(
                version,
                Self::V6_MIXED_CHUNK_ID_KEYS | Self::V7_MULTI_EXTENT_CHUNKS
            )
    }

    pub fn get_version(&self) -> Result<u8> {
        match self.rocksdb.get(MetaKey::version_key())? {
            Some(value) if value.len() == 1 => Ok(value[0]),
            Some(value) => Err(Error::InvalidArg(format!(
                "invalid version: {:?}",
                value.as_ref()
            ))),
            None => Ok(0),
        }
    }

    pub fn set_version(&self, version: u8) -> Result<()> {
        self.rocksdb.put(MetaKey::version_key(), [version], true)
    }

    /// Complete legacy metadata upgrades before enabling V7 multi-extent writes.
    /// Legacy V0..V3 encoded keys must have a mode byte below 0x80 in their
    /// original IDs; verify this before any migration writes.
    pub(crate) fn upgrade_version(&self) -> Result<()> {
        let version = self.get_version()?;
        if !Self::is_supported_version(version) {
            return Err(Error::MetaError(format!(
                "unsupported database version {version}"
            )));
        }
        self.validate_format_prefix_len(version)?;
        if version == Self::LATEST_VERSION {
            return Ok(());
        }
        if self.config.rocksdb.read_only {
            return Err(Error::MetaError(format!(
                "database version {version} requires a writable upgrade to V7"
            )));
        }

        if Self::uses_v3_chunk_id_keys(version) {
            self.check_legacy_chunk_id_markers()?;
            if version < Self::V2_TIMESTAMP_WITH_META {
                let mut batch = RocksDB::new_write_batch();
                self.remove_range_mut(MetaKey::TIMESTAMP_KEY_PREFIX, &mut batch)?;
                self.write(batch, true)?;
                self.upgrade_etag_to_checksum()?;
            }
            if version < Self::V3_FRAGMENT_CHECKSUMS_BACKFILL {
                self.add_existing_chunks_to_backfill()?;
            }
            let mut batch = RocksDB::new_write_batch();
            self.publish_v6_format_mut(&mut batch);
            self.write(batch, true)?;
        }
        // Publish the gate before a caller can persist multi-extent metadata.
        self.set_version(Self::LATEST_VERSION)?;
        tracing::info!(
            "upgrade version {version} -> {} successful!",
            Self::LATEST_VERSION
        );
        Ok(())
    }

    /// V3 complements every ID byte, so original markers >= 0x80 are stored
    /// below 0x80. Within each namespace those unsafe keys precede all safe
    /// markers. Once a safe marker is reached, seek past the entire namespace
    /// instead of walking every chunk. Access-only records need the same check.
    fn check_legacy_chunk_id_markers(&self) -> Result<()> {
        const MAX_DIAGNOSTICS: usize = 10;
        let prefix_len = self.config.prefix_len;
        let mut invalid = 0;
        let mut it = self.iterator();
        'families: for family in [
            MetaKey::CHUNK_META_KEY_PREFIX,
            MetaKey::ACCESS_TIMESTAMP_KEY_PREFIX,
        ] {
            it.seek([family])?;
            while it.valid() {
                let key = it.key().unwrap();
                if key.first() != Some(&family) {
                    break;
                }
                let Some(&marker) = key[1..].get(prefix_len) else {
                    // A short prefix or namespace-only ID has no mode marker.
                    // Do not skip its descendants, which may contain unsafe IDs.
                    it.next();
                    continue;
                };
                if marker < 0x80 {
                    let chunk_id = MetaKey::parse_v3_chunk_meta_key(key);
                    let diagnostic = format!(
                        "chunk_engine: refusing legacy ID upgrade: family={family} prefix_len={prefix_len} db_key={} chunk_id={}",
                        hex::encode(key),
                        hex::encode(&chunk_id),
                    );
                    eprintln!("{diagnostic}");
                    tracing::error!("{diagnostic}");
                    invalid += 1;
                    if invalid == MAX_DIAGNOSTICS {
                        break 'families;
                    }
                    it.next();
                } else {
                    let mut next_namespace = key[..1 + prefix_len].to_vec();
                    // Including the family byte handles an all-0xff namespace
                    // and prefix_len=0 by seeking to the next metadata family.
                    let last = next_namespace
                        .iter()
                        .rposition(|byte| *byte != 0xff)
                        .unwrap();
                    next_namespace[last] += 1;
                    next_namespace.truncate(last + 1);
                    it.seek(next_namespace)?;
                }
            }
            it.status()?;
        }
        if invalid != 0 {
            return Err(Error::MetaError(format!(
                "cannot upgrade legacy metadata to V6: chunk ID markers >= 0x80 exist; printed {invalid} key(s) to stderr (limit {MAX_DIAGNOSTICS})"
            )));
        }
        Ok(())
    }

    fn publish_v6_format_mut(&self, batch: &mut WriteBatch) {
        batch.put(
            MetaKey::used_size_prefix_len_key(),
            (self.config.prefix_len as u32).to_le_bytes(),
        );
        batch.put(MetaKey::version_key(), [Self::V6_MIXED_CHUNK_ID_KEYS]);
    }

    fn add_existing_chunks_to_backfill(&self) -> Result<()> {
        const BATCH_SIZE_BYTES: usize = 16 << 20;
        let mut batch = RocksDB::new_write_batch();
        let mut it = self.iterator();
        it.iterate(MetaKey::chunk_meta_key_prefix(), |key, _| {
            let chunk_id = MetaKey::parse_v3_chunk_meta_key(key);
            self.add_backfill_mut(&chunk_id, &mut batch);
            if batch.size_in_bytes() >= BATCH_SIZE_BYTES {
                self.write(std::mem::take(&mut batch), false)?;
            }
            Ok(())
        })?;
        if !batch.is_empty() {
            self.write(batch, true)?;
        }
        Ok(())
    }

    pub fn upgrade_etag_to_checksum(&self) -> Result<u64> {
        const BATCH_SIZE_BYTES: usize = 16 << 20;

        let mut write_batch = RocksDB::new_write_batch();
        let mut it = self.iterator();
        let mut total: u64 = 0;

        it.iterate(MetaKey::chunk_meta_key_prefix(), |key, value| {
            let mut chunk_meta = ChunkMeta::deserialize(value)
                .map_err(|e| Error::deserialize_err("ChunkMeta", "upgrade_etag", value, e))?;
            chunk_meta.etag = ETag::from(chunk_meta.checksum.to_le_bytes().as_slice());
            Self::with_tls_bytes(|bytes| {
                chunk_meta
                    .serialize_to(bytes)
                    .map_err(|e| Error::serialize_err("ChunkMeta", "upgrade_etag", e))?;
                write_batch.put(key, &bytes[..]);
                Ok(())
            })?;
            total += 1;

            if write_batch.size_in_bytes() >= BATCH_SIZE_BYTES {
                self.write(std::mem::take(&mut write_batch), false)?;
            }
            Ok(())
        })?;

        if !write_batch.is_empty() {
            self.write(write_batch, true)?;
        }

        Ok(total)
    }

    pub fn remove_range_mut(&self, prefix: u8, write_batch: &mut WriteBatch) -> Result<()> {
        if prefix == MetaKey::CHUNK_META_KEY_PREFIX
            || prefix == MetaKey::GROUP_BITS_KEY_PERFIX
            || prefix == MetaKey::POS_TO_CHUNK_KEY_PREFIX
            || prefix == MetaKey::USED_SIZE_KEY_PREFIX
            || prefix == MetaKey::USED_SIZE_PREFIX_LEN_KEY
        {
            return Err(Error::InvalidArg(format!("invalid remove range: {prefix}")));
        }

        write_batch.delete_range(&[prefix], &[prefix + 1]);
        Ok(())
    }

    /// Add a chunk ID to the backfill queue.
    pub fn add_backfill_mut(&self, chunk_id: &[u8], write_batch: &mut WriteBatch) {
        let key = MetaKey::backfill_key(chunk_id);
        write_batch.put(key, []);
    }

    /// Remove a chunk ID from the backfill queue.
    pub fn remove_backfill(&self, chunk_id: &[u8], sync: bool) -> Result<()> {
        let key = MetaKey::backfill_key(chunk_id);
        self.rocksdb.delete(key, sync)
    }

    /// Remove a chunk ID from the backfill queue in a write batch.
    pub fn remove_backfill_mut(&self, chunk_id: &[u8], write_batch: &mut WriteBatch) {
        write_batch.delete(MetaKey::backfill_key(chunk_id));
    }

    /// Update the chunk meta with new fragment checksums.
    pub fn update_fragment_checksums_mut(
        &self,
        chunk_id: &[u8],
        chunk_meta: &ChunkMeta,
        write_batch: &mut WriteBatch,
    ) -> Result<()> {
        let chunk_meta_key = MetaKey::chunk_meta_key(chunk_id, self.config.prefix_len);
        Self::with_tls_bytes(|bytes| {
            chunk_meta.serialize_to(bytes).map_err(|e| {
                Error::serialize_err("ChunkMeta", "update_fragment_checksums_mut", e)
            })?;
            write_batch.put(chunk_meta_key, bytes.as_slice());
            Ok(())
        })
    }

    /// Count the remaining backfill chunks.
    pub fn count_backfill(&self) -> Result<u64> {
        let mut it = self.iterator();
        let count = it.iterate(MetaKey::backfill_key_prefix(), |_, _| Ok(()))?;
        Ok(count as u64)
    }

    fn init_dirty_epoch(&mut self) -> Result<()> {
        let mut max_epoch = 0;
        let mut it = self.iterator();
        it.iterate(MetaKey::dirty_chunk_epoch_key_prefix(), |key, _| {
            let (epoch, _) = MetaKey::parse_dirty_chunk_epoch_key(key)?;
            max_epoch = max_epoch.max(epoch);
            Ok(())
        })?;
        // No delayed batch or cleanup survives a process restart. Existing
        // keys are the only epochs that must not be reused by new writes.
        let next = max_epoch
            .checked_add(1)
            .ok_or_else(|| Error::MetaError("dirty epoch exhausted".into()))?;
        self.dirty_epoch.store(next, Ordering::SeqCst);
        Ok(())
    }

    /// Mark a chunk dirty AFTER its physical writes have completed. Publish
    /// this marker in the same batch as the corresponding metadata or WAL.
    /// Sampling the epoch before I/O would let a cleanup miss unsynced data.
    pub fn add_dirty_chunk_mut(&self, chunk_id: &[u8], write_batch: &mut WriteBatch) {
        let epoch = self.dirty_epoch.load(Ordering::SeqCst);
        let key = MetaKey::dirty_chunk_epoch_key(epoch, chunk_id);
        write_batch.put(key, []);
    }

    /// Visit a single snapshot of legacy markers and epochs up to `max_epoch`.
    fn for_each_dirty_chunk(
        &self,
        max_epoch: u64,
        mut visit: impl FnMut(&[u8], Bytes) -> Result<()>,
    ) -> Result<()> {
        let mut it = self.iterator();
        for prefix in [
            MetaKey::dirty_chunk_key_prefix(),
            MetaKey::dirty_chunk_epoch_key_prefix(),
        ] {
            it.seek(&prefix)?;
            while it.valid() {
                let key = it.key().unwrap();
                if !key.starts_with(prefix.as_ref()) {
                    break;
                }
                let chunk_id = if key[0] == MetaKey::DIRTY_CHUNK_KEY_PREFIX {
                    MetaKey::parse_dirty_chunk_key(key)?
                } else {
                    let (epoch, chunk_id) = MetaKey::parse_dirty_chunk_epoch_key(key)?;
                    if epoch > max_epoch {
                        break;
                    }
                    chunk_id
                };
                visit(key, chunk_id)?;
                it.next();
            }
            it.status()?;
        }
        Ok(())
    }

    /// Seal the current epoch, sync its physical data, then remove its markers.
    /// `sync` must flush the chunk filesystem and report any failure. Startup
    /// data recovery must finish before this method is used for maintenance.
    ///
    /// A writer that sampled an old epoch finished its I/O before the switch,
    /// so even a late marker is safe to delete after `sync`. A marker published
    /// after the cleanup snapshot can remain until the next cleanup. Writers
    /// sampling a newer epoch use different keys and cannot be deleted here.
    /// Concurrent cleanups each keep their own cutoff; failed syncs never roll
    /// the epoch back. Returns distinct chunk IDs in the cleaned snapshot,
    /// which may still have newer markers or also be visited by another cleanup.
    pub fn sync_and_clear_dirty_chunks(&self, sync: impl FnOnce() -> Result<()>) -> Result<u64> {
        const BATCH_SIZE: usize = 4096;
        let cutoff = self
            .dirty_epoch
            .try_update(Ordering::SeqCst, Ordering::SeqCst, |epoch| {
                epoch.checked_add(1)
            })
            .map_err(|_| Error::MetaError("dirty epoch exhausted".into()))?;
        sync()?;

        // New writes never use legacy keys. All epoch keys selected below
        // refer to I/O covered by this sync, even if published after it.
        let mut cleared = FastHashSet::default();
        let mut write_batch = RocksDB::new_write_batch();
        self.for_each_dirty_chunk(cutoff, |key, chunk_id| {
            write_batch.delete(key);
            cleared.insert(chunk_id);
            if write_batch.len() >= BATCH_SIZE {
                self.write(std::mem::take(&mut write_batch), false)?;
            }
            Ok(())
        })?;
        // An empty final batch also syncs previous full batches, including the
        // case where the marker count is an exact multiple of BATCH_SIZE.
        if !cleared.is_empty() {
            self.write(write_batch, true)?;
        }
        Ok(cleared.len() as u64)
    }

    /// Query distinct dirty chunk IDs, including legacy and multiple epochs.
    pub fn query_dirty_chunks(&self) -> Result<Vec<Bytes>> {
        let mut ids = FastHashSet::default();
        self.for_each_dirty_chunk(u64::MAX, |_, chunk_id| {
            ids.insert(chunk_id);
            Ok(())
        })?;
        Ok(ids.into_iter().collect())
    }

    /// Count the number of dirty chunks.
    pub fn count_dirty_chunks(&self) -> Result<u64> {
        Ok(self.query_dirty_chunks()?.len() as u64)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sync_test_store(prefix_len: usize) -> (tempfile::TempDir, MetaStore) {
        let dir = tempfile::tempdir().unwrap();
        let store = MetaStore::open(&MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            prefix_len,
        })
        .unwrap();
        (dir, store)
    }

    fn persist_recovery_chunks(store: &MetaStore, chunks: &[(&[u8], ChunkMeta, bool)]) {
        let mut batch = RocksDB::new_write_batch();
        for (id, meta, is_remove) in chunks {
            store
                .persist_writing_chunk_mut(id, meta, *is_remove, &mut batch)
                .unwrap();
        }
        store.write(batch, true).unwrap();
    }

    fn recovery_group_state(store: &MetaStore, group: GroupId) -> GroupState {
        match store.rocksdb.get(MetaKey::group_bits_key(group)).unwrap() {
            Some(bits) => GroupState::from(bits.as_ref()).unwrap(),
            None => GroupState::empty(),
        }
    }

    #[test]
    fn test_multi_extent_commit_preserves_shared_positions_and_accounts_capacity() {
        let (_dir, store) = sync_test_store(1);
        let group = GroupId::new(CHUNK_SIZE_SMALL, 0, 0);
        let initial = ChunkMeta {
            pos: Position::new(group, 0),
            len: CHUNK_SIZE_SMALL.0 as u32,
            ..Default::default()
        };
        store.add_chunk(b"p/chunk", &initial, true).unwrap();
        let grown = ChunkMeta {
            additional_positions: vec![Position::new(group, 1)].into(),
            len: initial.len + 1,
            ..initial.clone()
        };
        store
            .move_chunk(b"p/chunk", &initial, &grown, true)
            .unwrap();
        assert_eq!(store.query_used_size(b"p").unwrap(), 2 * CHUNK_SIZE_SMALL.0);
        assert_eq!(recovery_group_state(&store, group).count(), 2);
        for pos in grown.positions() {
            assert_eq!(
                store
                    .rocksdb
                    .get(MetaKey::pos_to_chunk_key(pos))
                    .unwrap()
                    .unwrap()
                    .as_ref(),
                b"p/chunk"
            );
        }
        // Replacing the head while retaining the old second extent exercises
        // position set differences independently of their logical indices.
        let moved = ChunkMeta {
            pos: Position::new(group, 2),
            ..grown.clone()
        };
        store.move_chunk(b"p/chunk", &grown, &moved, true).unwrap();
        assert_eq!(store.query_used_size(b"p").unwrap(), 2 * CHUNK_SIZE_SMALL.0);
        assert!(!recovery_group_state(&store, group).check(0));
        assert!(recovery_group_state(&store, group).check(1));
        assert!(recovery_group_state(&store, group).check(2));
        assert_eq!(store.get_chunk_meta(b"p/chunk").unwrap().unwrap(), moved);
        store.remove(b"p/chunk", &moved, true).unwrap();
        assert_eq!(store.query_used_size(b"p").unwrap(), 0);
        assert!(recovery_group_state(&store, group).is_empty());
        for pos in moved.positions() {
            assert!(store
                .rocksdb
                .get(MetaKey::pos_to_chunk_key(pos))
                .unwrap()
                .is_none());
        }
    }

    #[test]
    fn test_multi_extent_recovery_reserves_only_new_tail() {
        let (_dir, mut store) = sync_test_store(1);
        let group = GroupId::new(CHUNK_SIZE_SMALL, 0, 0);
        let committed = ChunkMeta {
            pos: Position::new(group, 0),
            additional_positions: vec![Position::new(group, 1)].into(),
            len: 2 * CHUNK_SIZE_SMALL.0 as u32,
            ..Default::default()
        };
        store.add_chunk(b"p/chunk", &committed, true).unwrap();
        let mut pending = committed.clone();
        let tail = Position::new(group, 2);
        pending.additional_positions.push(tail);
        pending.len += 1;
        persist_recovery_chunks(&store, &[(b"p/chunk", pending.clone(), false)]);
        let recovered = store.occupy_uncommitted_positions().unwrap();
        assert_eq!(recovered[0].2, vec![tail]);
        assert_eq!(recovered, store.occupy_uncommitted_positions().unwrap());
        assert_eq!(recovery_group_state(&store, group).count(), 3);
        // Temporary pending reservations never contribute to committed usage.
        assert_eq!(
            store.query_used_size(b"p").unwrap(),
            committed.capacity() as u64
        );
        store.vacate_uncommitted_positions(recovered).unwrap();
        assert_eq!(recovery_group_state(&store, group).count(), 2);
        assert!(!recovery_group_state(&store, group).check(tail.index()));
        for pos in committed.positions() {
            assert_eq!(
                store
                    .rocksdb
                    .get(MetaKey::pos_to_chunk_key(pos))
                    .unwrap()
                    .unwrap()
                    .as_ref(),
                b"p/chunk"
            );
        }
    }

    #[test]
    fn test_multi_extent_recovery_rejects_secondary_owner_collision_atomically() {
        let (_dir, mut store) = sync_test_store(1);
        let group = GroupId::new(CHUNK_SIZE_SMALL, 0, 0);
        let owner = ChunkMeta {
            pos: Position::new(group, 0),
            ..Default::default()
        };
        store.add_chunk(b"p/owner", &owner, true).unwrap();
        let pending = ChunkMeta {
            pos: Position::new(group, 1),
            additional_positions: vec![owner.pos].into(),
            len: CHUNK_SIZE_SMALL.0 as u32 + 1,
            ..Default::default()
        };
        persist_recovery_chunks(&store, &[(b"p/pending", pending.clone(), false)]);
        assert!(matches!(
            store.occupy_uncommitted_positions(),
            Err(Error::MetaError(_))
        ));
        assert_eq!(recovery_group_state(&store, group).count(), 1);
        assert!(store
            .rocksdb
            .get(MetaKey::pos_to_chunk_key(pending.pos))
            .unwrap()
            .is_none());
    }

    #[test]
    fn test_v6_contiguous_metadata_upgrades_to_v7_without_rewriting_records() {
        let (dir, store) = sync_test_store(1);
        let meta = ChunkMeta {
            pos: Position::default(),
            ..Default::default()
        };
        store.add_chunk(b"p/chunk", &meta, true).unwrap();
        let key = MetaKey::chunk_meta_key(b"p/chunk", 1);
        let old_bytes = store.rocksdb.get(&key).unwrap().unwrap().as_ref().to_vec();
        store
            .set_version(MetaStore::V6_MIXED_CHUNK_ID_KEYS)
            .unwrap();
        let mut config = store.config.clone();
        drop(store);
        config.rocksdb.create = false;
        config.rocksdb.read_only = true;
        assert!(matches!(MetaStore::open(&config), Err(Error::MetaError(_))));
        config.rocksdb.read_only = false;
        let store = MetaStore::open(&config).unwrap();
        assert_eq!(
            store.get_version().unwrap(),
            MetaStore::V7_MULTI_EXTENT_CHUNKS
        );
        assert_eq!(store.get_chunk_meta(b"p/chunk").unwrap().unwrap(), meta);
        assert_eq!(store.rocksdb.get(key).unwrap().unwrap().as_ref(), old_bytes);
        drop(store);
        drop(dir);
    }

    #[test]
    fn test_recovery_rejects_pending_collision_with_committed_position() {
        for missing_mapping in [false, true] {
            let (_dir, mut store) = sync_test_store(1);
            let meta = ChunkMeta::default();
            store.add_chunk(b"a/chunk", &meta, true).unwrap();
            persist_recovery_chunks(&store, &[(b"b/chunk", meta.clone(), false)]);
            let key = MetaKey::pos_to_chunk_key(meta.pos);
            if missing_mapping {
                store.rocksdb.delete(&key, true).unwrap();
            }

            assert!(matches!(
                store.occupy_uncommitted_positions(),
                Err(Error::MetaError(_))
            ));
            assert_eq!(store.config.prefix_len, 1);
            let owner = store.rocksdb.get(key).unwrap();
            assert_eq!(
                owner.as_ref().map(|owner| owner.as_ref()),
                if missing_mapping {
                    None
                } else {
                    Some(b"a/chunk".as_slice())
                }
            );
            assert!(recovery_group_state(&store, meta.pos.group_id()).check(meta.pos.index()));
        }
    }

    #[test]
    fn test_recovery_rejects_pending_collision_before_publishing_batch() {
        let (_dir, mut store) = sync_test_store(1);
        let meta = ChunkMeta::default();
        persist_recovery_chunks(
            &store,
            &[
                (b"a/chunk", meta.clone(), false),
                (b"b/chunk", meta.clone(), false),
            ],
        );

        assert!(matches!(
            store.occupy_uncommitted_positions(),
            Err(Error::MetaError(message)) if message.contains("uncommitted position owner conflict")
        ));
        assert!(store
            .rocksdb
            .get(MetaKey::pos_to_chunk_key(meta.pos))
            .unwrap()
            .is_none());
        assert!(recovery_group_state(&store, meta.pos.group_id()).is_empty());
        for id in [b"a/chunk", b"b/chunk"] {
            assert!(store
                .rocksdb
                .get(MetaKey::writing_chunk_key(id))
                .unwrap()
                .is_some());
        }
    }

    #[test]
    fn test_recovery_does_not_validate_committed_reverse_mapping() {
        for cow in [false, true] {
            for missing_mapping in [false, true] {
                let (_dir, mut store) = sync_test_store(1);
                let meta = ChunkMeta::default();
                store.add_chunk(b"a/chunk", &meta, true).unwrap();
                let mut writing_meta = meta.clone();
                writing_meta.chunk_ver += 1;
                if cow {
                    writing_meta.pos = Position::new(meta.pos.group_id(), 1);
                }
                persist_recovery_chunks(&store, &[(b"a/chunk", writing_meta.clone(), false)]);
                let key = MetaKey::pos_to_chunk_key(meta.pos);
                if missing_mapping {
                    store.rocksdb.delete(&key, true).unwrap();
                } else {
                    store.rocksdb.put(&key, b"b/chunk", true).unwrap();
                }

                // Recovery trusts committed metadata and only checks conflicts
                // for independent pending positions before reserving them.
                let recovered = store.occupy_uncommitted_positions().unwrap();
                assert_eq!(
                    recovered,
                    vec![(
                        b"a/chunk".as_slice().into(),
                        writing_meta.clone(),
                        if cow { vec![writing_meta.pos] } else { vec![] },
                        false
                    )]
                );
                let owner = store.rocksdb.get(key).unwrap();
                assert_eq!(
                    owner.as_ref().map(|owner| owner.as_ref()),
                    if missing_mapping {
                        None
                    } else {
                        Some(b"b/chunk".as_slice())
                    }
                );
                let bits = recovery_group_state(&store, meta.pos.group_id());
                assert_eq!(bits.count(), if cow { 2 } else { 1 });
                assert!(bits.check(meta.pos.index()));
                if cow {
                    assert_eq!(
                        store
                            .rocksdb
                            .get(MetaKey::pos_to_chunk_key(writing_meta.pos))
                            .unwrap()
                            .unwrap()
                            .as_ref(),
                        b"a/chunk"
                    );
                }
                store.vacate_uncommitted_positions(recovered).unwrap();
                assert_eq!(recovery_group_state(&store, meta.pos.group_id()).count(), 1);
            }
        }
    }

    #[test]
    fn test_recovery_append_cow_inline_and_idempotent_occupy() {
        let (_dir, mut store) = sync_test_store(1);
        let group = GroupId::default();
        let meta_at = |index| ChunkMeta {
            pos: Position::new(group, index),
            ..Default::default()
        };
        let inline = ChunkMeta {
            pos: Position::null(),
            ..Default::default()
        };
        let committed = [
            (b"p/append".as_slice(), meta_at(0)),
            (b"p/remove", meta_at(1)),
            (b"p/cow", meta_at(2)),
            (b"p/to-inline", meta_at(3)),
            (b"p/from-inline", inline.clone()),
        ];
        for (id, meta) in &committed {
            store.add_chunk(id, meta, true).unwrap();
        }
        let mut append = meta_at(0);
        append.chunk_ver += 1;
        append.len += 1;
        persist_recovery_chunks(
            &store,
            &[
                (b"p/append", append, false),
                (b"p/remove", meta_at(1), true),
                (b"p/cow", meta_at(4), false),
                (b"p/to-inline", inline.clone(), false),
                (b"p/from-inline", meta_at(5), false),
                (b"p/new", meta_at(6), false),
                (b"p/new-inline", inline, false),
            ],
        );

        let recovered = store.occupy_uncommitted_positions().unwrap();
        assert_eq!(recovered.len(), 7);
        assert_eq!(
            recovered
                .iter()
                .filter(|(_, _, occupied, _)| !occupied.is_empty())
                .count(),
            3
        );
        for (id, meta, occupied, is_remove) in &recovered {
            assert_eq!(
                !occupied.is_empty(),
                [b"p/cow".as_slice(), b"p/from-inline", b"p/new"].contains(&id.as_ref())
            );
            assert_eq!(*is_remove, id.as_ref() == b"p/remove");
            if !meta.pos.is_null() {
                assert_eq!(
                    store
                        .rocksdb
                        .get(MetaKey::pos_to_chunk_key(meta.pos))
                        .unwrap()
                        .unwrap()
                        .as_ref(),
                    id.as_ref()
                );
            }
        }
        assert_eq!(recovery_group_state(&store, group).count(), 7);
        assert!(store
            .rocksdb
            .get(MetaKey::pos_to_chunk_key(Position::null()))
            .unwrap()
            .is_none());

        // A restart after occupy but before vacate must preserve the original owner.
        assert_eq!(recovered, store.occupy_uncommitted_positions().unwrap());
        store.vacate_uncommitted_positions(recovered).unwrap();
        let bits = recovery_group_state(&store, group);
        assert_eq!(bits.count(), 4);
        for (id, meta) in &committed {
            if !meta.pos.is_null() {
                assert_eq!(
                    store
                        .rocksdb
                        .get(MetaKey::pos_to_chunk_key(meta.pos))
                        .unwrap()
                        .unwrap()
                        .as_ref(),
                    *id
                );
                assert!(bits.check(meta.pos.index()));
            }
        }
        for index in 4..7 {
            let pos = Position::new(group, index);
            assert!(!bits.check(index));
            assert!(store
                .rocksdb
                .get(MetaKey::pos_to_chunk_key(pos))
                .unwrap()
                .is_none());
        }
    }

    fn sync_committed_page(
        store: &MetaStore,
        prefix: &[u8],
        begin: &SyncChunkBoundary,
        upper: &SyncChunkBoundary,
        max: u64,
    ) -> Result<SyncChunkPage> {
        store.validate_sync_chunk_page(prefix, begin, upper, max)?;
        let mut it = store.sync_chunk_iterator(prefix, begin, max)?;
        store.query_sync_chunk_page_from_iterator(&mut it, prefix, begin, upper, max)
    }

    #[test]
    fn test_sync_page_validation_and_empty_ranges() {
        use SyncChunkBoundary::{ChunkId, End, Start};
        let (_dir, store) = sync_test_store(1);
        assert!(matches!(
            sync_committed_page(&store, b"p", &Start, &End, 0),
            Err(Error::InvalidArg(_))
        ));
        for prefix in [b"".as_slice(), b"pp"] {
            assert!(matches!(
                sync_committed_page(&store, prefix, &Start, &End, 1),
                Err(Error::InvalidArg(_))
            ));
        }
        let empty_id = ChunkId(Bytes::new());
        for (begin, upper) in [(&End, &Start), (&empty_id, &Start), (&End, &empty_id)] {
            assert!(matches!(
                sync_committed_page(&store, b"p", begin, upper, 1),
                Err(Error::InvalidArg(_))
            ));
        }
        for bound in [&Start, &empty_id, &End] {
            let page = sync_committed_page(&store, b"p", bound, bound, 1).unwrap();
            assert!(page.entries.is_empty());
            assert_eq!(&page.covered_end, bound);
            assert!(page.reached_upper_bound);
        }
        let page = sync_committed_page(&store, b"p", &Start, &End, u64::MAX).unwrap();
        assert!(page.entries.is_empty());
        assert_eq!(page.covered_end, End);
        assert!(page.reached_upper_bound);
    }

    #[test]
    fn test_sync_page_binary_order_prefix_isolation_and_limit() {
        use SyncChunkBoundary::{ChunkId, End, Start};
        let (_dir, store) = sync_test_store(2);
        let prefix = [0x00, 0xff];
        let ids: &[&[u8]] = &[&[], &[0xff], &[0xff, 0], &[0xff, 0xff], &[0], &[0, 0]];
        for (index, id) in ids.iter().enumerate() {
            let meta = ChunkMeta {
                chain_ver: 17,
                chunk_ver: index as u32,
                checksum: 100 + index as u32,
                ..Default::default()
            };
            let mut full_id = prefix.to_vec();
            full_id.extend_from_slice(id);
            store.add_chunk(&full_id, &meta, false).unwrap();
            // Corrupt access fields would fail the old full query; sync must not
            // read this separate key space at all.
            store
                .rocksdb
                .put(MetaKey::access_timestamp_key(&full_id, 2), [], false)
                .unwrap();
        }
        store
            .add_chunk(&[0, 0xfe, 0xff], &ChunkMeta::default(), false)
            .unwrap();
        store
            .add_chunk(&[1, 0xff, 0xff], &ChunkMeta::default(), false)
            .unwrap();

        let mut begin = Start;
        let mut collected = Vec::new();
        for (index, expected_id) in ids.iter().enumerate() {
            let page = sync_committed_page(&store, &prefix, &begin, &End, 1).unwrap();
            assert_eq!(page.entries.len(), 1);
            assert_eq!(page.entries[0].0.as_slice(), *expected_id);
            assert_eq!(
                page.entries[0].1,
                SyncChunkMeta {
                    chain_ver: 17,
                    chunk_ver: index as u32,
                    checksum: 100 + index as u32,
                    uncommitted: false,
                }
            );
            assert!(page.covered_end > begin);
            if index + 1 < ids.len() {
                assert_eq!(page.covered_end, ChunkId(Bytes::from(ids[index + 1])));
                assert!(!page.reached_upper_bound);
            } else {
                assert_eq!(page.covered_end, End);
                assert!(page.reached_upper_bound);
            }
            collected.extend(page.entries);
            begin = page.covered_end;
        }
        assert_eq!(collected.len(), ids.len());
        let empty = sync_committed_page(&store, &[2, 0xff], &Start, &End, 1).unwrap();
        assert!(empty.entries.is_empty());
        assert_eq!(empty.covered_end, End);
    }

    #[test]
    fn test_sync_page_deleted_boundary_and_bounded_subpages() {
        use SyncChunkBoundary::{ChunkId, End, Start};
        let (_dir, store) = sync_test_store(1);
        for id in b"abcdef" {
            store
                .add_chunk(&[b'p', *id], &ChunkMeta::default(), false)
                .unwrap();
        }
        let first = sync_committed_page(&store, b"p", &Start, &End, 1).unwrap();
        assert_eq!(first.entries[0].0.as_slice(), b"f");
        assert_eq!(first.covered_end, ChunkId(Bytes::from(b"e".as_slice())));
        store
            .rocksdb
            .delete(MetaKey::chunk_meta_key(b"pe", 1), false)
            .unwrap();

        let upper = ChunkId(Bytes::from(b"a".as_slice()));
        let mut begin = first.covered_end;
        let mut ids = Vec::new();
        loop {
            let page = sync_committed_page(&store, b"p", &begin, &upper, 1).unwrap();
            assert!(page.covered_end > begin);
            for (id, _) in page.entries {
                assert!(begin.cmp_chunk_id(&id).is_le());
                assert!(upper.cmp_chunk_id(&id).is_gt());
                ids.push(id);
            }
            begin = page.covered_end;
            if page.reached_upper_bound {
                break;
            }
        }
        assert_eq!(begin, upper);
        assert_eq!(
            ids,
            vec![
                Bytes::from(b"d".as_slice()),
                Bytes::from(b"c".as_slice()),
                Bytes::from(b"b".as_slice())
            ]
        );
    }

    #[test]
    fn test_sync_page_metadata_errors_and_boundary_only_record() {
        use SyncChunkBoundary::{ChunkId, End, Start};
        let (_dir, store) = sync_test_store(0);
        store.add_chunk(b"b", &ChunkMeta::default(), false).unwrap();
        store
            .rocksdb
            .put(MetaKey::chunk_meta_key(b"a", 0), [], false)
            .unwrap();

        let first = sync_committed_page(&store, b"", &Start, &End, 1).unwrap();
        assert_eq!(first.entries[0].0.as_slice(), b"b");
        assert_eq!(first.covered_end, ChunkId(Bytes::from(b"a".as_slice())));
        assert!(!first.reached_upper_bound);
        assert!(matches!(
            sync_committed_page(&store, b"", &first.covered_end, &End, 1),
            Err(Error::SerializationError(_))
        ));
        assert!(matches!(
            sync_committed_page(&store, b"", &Start, &End, 2),
            Err(Error::SerializationError(_))
        ));
        // A corrupt value at the excluded upper bound is not part of the page.
        let bounded = sync_committed_page(&store, b"", &Start, &first.covered_end, 2).unwrap();
        assert_eq!(bounded.entries.len(), 1);
        assert_eq!(bounded.covered_end, first.covered_end);
        assert!(bounded.reached_upper_bound);
    }

    #[test]
    fn test_sync_page_iterator_errors_from_seek_and_next() {
        use SyncChunkBoundary::{ChunkId, End, Start};
        let (_dir, store) = sync_test_store(0);
        store.add_chunk(b"b", &ChunkMeta::default(), false).unwrap();
        // The merge operator deliberately rejects chunk-meta operands, causing
        // an iterator error when a seek or next reaches this key.
        let mut batch = RocksDB::new_write_batch();
        batch.merge(MetaKey::chunk_meta_key(b"a", 0), []);
        store.write(batch, false).unwrap();

        assert!(matches!(
            store.sync_chunk_iterator(b"", &ChunkId(Bytes::from(b"a".as_slice())), 1),
            Err(Error::RocksDBError(_))
        ));
        let mut it = store.sync_chunk_iterator(b"", &Start, 1).unwrap();
        assert_eq!(
            MetaKey::parse_chunk_meta_key(it.key().unwrap(), 0).as_slice(),
            b"b"
        );
        assert!(matches!(
            store.query_sync_chunk_page_from_iterator(&mut it, b"", &Start, &End, 1),
            Err(Error::RocksDBError(_))
        ));
    }

    #[test]
    fn test_query_uncommitted_chunks_propagates_iterator_error() {
        let dir = tempfile::tempdir().unwrap();
        let meta_store = MetaStore::open(&MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        })
        .unwrap();

        let mut write_batch = RocksDB::new_write_batch();
        meta_store
            .persist_writing_chunk_mut(b"a", &ChunkMeta::default(), false, &mut write_batch)
            .unwrap();
        // MetaMergeOp does not support merge operands for writing-chunk keys. RocksDB
        // reports this corruption only when iteration advances from the valid entry.
        write_batch.merge(MetaKey::writing_chunk_key(b"b"), []);
        meta_store.write(write_batch, false).unwrap();

        assert!(matches!(
            meta_store.query_uncommitted_chunks(&[]),
            Err(Error::RocksDBError(_))
        ));
    }

    #[test]
    fn test_meta_store_normal() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        let chunk_id = "1000".as_bytes();
        let chunk_meta = meta_store.get_chunk_meta(chunk_id).unwrap();
        assert!(chunk_meta.is_none());

        let chunk_meta_in = ChunkMeta {
            chunk_ver: 1,
            ..Default::default()
        };
        meta_store
            .add_chunk(chunk_id, &chunk_meta_in, false)
            .unwrap();

        let chunk_id = "1000".as_bytes();
        let chunk_meta_out = meta_store.get_chunk_meta(chunk_id).unwrap().unwrap();
        assert_eq!(chunk_meta_in, chunk_meta_out);
        assert_eq!(meta_store.query_chunks([], "2", 10).unwrap().len(), 1);

        meta_store.remove(chunk_id, &chunk_meta_out, false).unwrap();

        let mut write_batch = RocksDB::new_write_batch();
        meta_store
            .remove_range_mut(MetaKey::CHUNK_META_KEY_PREFIX, &mut write_batch)
            .unwrap_err();

        meta_store
            .rocksdb
            .put(MetaKey::version_key(), [], false)
            .unwrap();
        meta_store.get_version().unwrap_err();
    }

    #[test]
    fn test_v6_format_locks_prefix_len_and_reopens_read_only() {
        let dir = tempfile::tempdir().unwrap();
        let mut config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            prefix_len: 1,
        };
        let id = b"p\x80\0\xff";
        let meta = ChunkMeta {
            chunk_ver: 42,
            ..Default::default()
        };
        let store = MetaStore::open(&config).unwrap();
        assert_eq!(store.get_version().unwrap(), MetaStore::LATEST_VERSION);
        assert_eq!(
            store
                .rocksdb
                .get(MetaKey::used_size_prefix_len_key())
                .unwrap()
                .unwrap()
                .as_ref(),
            &1u32.to_le_bytes()
        );
        store.add_chunk(id, &meta, true).unwrap();
        drop(store);

        config.rocksdb.create = false;
        config.prefix_len = 0;
        assert!(matches!(
            MetaStore::open(&config),
            Err(Error::InvalidArg(_))
        ));
        config.prefix_len = 2;
        assert!(matches!(
            MetaStore::open(&config),
            Err(Error::InvalidArg(_))
        ));
        config.prefix_len = 1;
        config.rocksdb.read_only = true;
        let store = MetaStore::open(&config).unwrap();
        assert_eq!(store.get_chunk_meta(id).unwrap(), Some(meta));
        assert_eq!(store.get_version().unwrap(), MetaStore::LATEST_VERSION);
    }

    #[test]
    fn test_legacy_format_upgrade_preserves_all_prior_migrations() {
        for version in 0..=MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL {
            let dir = tempfile::tempdir().unwrap();
            let config = MetaStoreConfig {
                rocksdb: RocksDBConfig {
                    path: dir.path().into(),
                    create: true,
                    ..Default::default()
                },
                prefix_len: 1,
            };
            let id = b"p\x7f\0\xff";
            let meta = ChunkMeta {
                timestamp: 42,
                checksum: 123,
                etag: ETag::from(b"legacy etag".as_slice()),
                ..Default::default()
            };
            let mut serialized = DownwardBytes::with_capacity(1024);
            meta.serialize_to(&mut serialized).unwrap();
            let db = RocksDB::open::<MetaMergeOp>(&config.rocksdb).unwrap();
            let mut batch = RocksDB::new_write_batch();
            batch.put(MetaKey::used_size_prefix_len_key(), 1u32.to_le_bytes());
            if version != 0 {
                batch.put(MetaKey::version_key(), [version]);
            }
            batch.put(MetaKey::v3_chunk_meta_key(id), &serialized[..]);
            batch.put(MetaKey::timestamp_key(42, id, 1), &serialized[..]);
            db.write(batch, true).unwrap();
            drop(db);

            let store = MetaStore::open(&config).unwrap();
            assert_eq!(store.get_version().unwrap(), MetaStore::LATEST_VERSION);
            let upgraded = store.get_chunk_meta(id).unwrap().unwrap();
            assert_eq!(upgraded.checksum, meta.checksum);
            let expected_etag = if version < MetaStore::V2_TIMESTAMP_WITH_META {
                ETag::from(meta.checksum.to_le_bytes().as_slice())
            } else {
                meta.etag.clone()
            };
            assert_eq!(upgraded.etag, expected_etag);
            assert_eq!(
                store
                    .rocksdb
                    .get(MetaKey::timestamp_key(42, id, 1))
                    .unwrap()
                    .is_some(),
                version >= MetaStore::V2_TIMESTAMP_WITH_META
            );
            assert_eq!(
                store
                    .rocksdb
                    .get(MetaKey::backfill_key(id))
                    .unwrap()
                    .is_some(),
                version < MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL
            );
            // Low-mode metadata keys keep their exact V3 bytes.
            assert!(store
                .rocksdb
                .get(MetaKey::v3_chunk_meta_key(id))
                .unwrap()
                .is_some());
        }
    }

    #[test]
    fn test_open_for_inspection_reads_legacy_without_upgrade() {
        let versions = (0..=MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL)
            .chain([MetaStore::V6_MIXED_CHUNK_ID_KEYS, MetaStore::LATEST_VERSION]);
        for version in versions {
            let dir = tempfile::tempdir().unwrap();
            let mut config = MetaStoreConfig {
                rocksdb: RocksDBConfig {
                    path: dir.path().into(),
                    create: true,
                    ..Default::default()
                },
                prefix_len: 1,
            };
            // A marker >= 0x80 would make the writable V3 upgrade refuse.
            let id = b"p\x81\0\xff";
            let meta = ChunkMeta {
                timestamp: 42,
                checksum: 123,
                ..Default::default()
            };
            let mut serialized = DownwardBytes::with_capacity(1024);
            meta.serialize_to(&mut serialized).unwrap();
            let legacy = MetaStore::uses_v3_chunk_id_keys(version);
            let key = if legacy {
                MetaKey::v3_chunk_meta_key(id)
            } else {
                MetaKey::chunk_meta_key(id, 1)
            };
            let db = RocksDB::open::<MetaMergeOp>(&config.rocksdb).unwrap();
            let mut batch = RocksDB::new_write_batch();
            batch.put(MetaKey::used_size_prefix_len_key(), 1u32.to_le_bytes());
            if version != 0 {
                batch.put(MetaKey::version_key(), [version]);
            }
            batch.put(&key, &serialized[..]);
            db.write(batch, true).unwrap();
            drop(db);

            config.rocksdb.create = false;
            config.rocksdb.read_only = false;
            assert!(matches!(
                MetaStore::open_for_inspection(&config),
                Err(Error::InvalidArg(_))
            ));
            config.rocksdb.read_only = true;
            let store = MetaStore::open_for_inspection(&config).unwrap();
            assert_eq!(store.get_version().unwrap(), version);
            let mut it = store.iterator();
            let mut seen = vec![];
            it.iterate(MetaKey::chunk_meta_key_prefix(), |key, value| {
                let chunk_id = if legacy {
                    MetaKey::parse_v3_chunk_meta_key(key)
                } else {
                    MetaKey::parse_chunk_meta_key(key, 1)
                };
                seen.push((chunk_id, ChunkMeta::deserialize(value).unwrap()));
                Ok(())
            })
            .unwrap();
            assert_eq!(seen, vec![(Bytes::from(&id[..]), meta.clone())]);
            drop(it);
            drop(store);

            // Inspection left the database at its original version.
            let db = RocksDB::open::<MetaMergeOp>(&config.rocksdb).unwrap();
            let stored = db.get(MetaKey::version_key()).unwrap();
            assert_eq!(stored.map(|v| v[0]).unwrap_or(0), version);
        }
    }

    #[test]
    fn test_missing_legacy_prefix_len_means_zero_and_upgrade_requires_writes() {
        let dir = tempfile::tempdir().unwrap();
        let mut config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            prefix_len: 0,
        };
        let db = RocksDB::open::<MetaMergeOp>(&config.rocksdb).unwrap();
        db.put(
            MetaKey::version_key(),
            [MetaStore::V3_FRAGMENT_CHECKSUMS_BACKFILL],
            true,
        )
        .unwrap();
        drop(db);

        config.prefix_len = 1;
        assert!(matches!(
            MetaStore::open(&config),
            Err(Error::InvalidArg(_))
        ));
        config.prefix_len = 0;
        config.rocksdb.read_only = true;
        assert!(matches!(MetaStore::open(&config), Err(Error::MetaError(_))));
        config.rocksdb.read_only = false;
        let store = MetaStore::open(&config).unwrap();
        assert_eq!(store.get_version().unwrap(), MetaStore::LATEST_VERSION);
        assert_eq!(
            store
                .rocksdb
                .get(MetaKey::used_size_prefix_len_key())
                .unwrap()
                .unwrap()
                .as_ref(),
            &0u32.to_le_bytes()
        );
    }

    #[test]
    fn test_invalid_format_metadata_is_rejected_before_mutation() {
        for (version, prefix_value) in [
            (vec![4], Some(0u32.to_le_bytes().to_vec())),
            (vec![5], Some(0u32.to_le_bytes().to_vec())),
            (
                vec![MetaStore::LATEST_VERSION + 1],
                Some(0u32.to_le_bytes().to_vec()),
            ),
            (vec![MetaStore::LATEST_VERSION], None),
            (vec![MetaStore::LATEST_VERSION], Some(vec![0])),
            (
                vec![MetaStore::LATEST_VERSION, 0],
                Some(0u32.to_le_bytes().to_vec()),
            ),
        ] {
            let dir = tempfile::tempdir().unwrap();
            let mut config = MetaStoreConfig {
                rocksdb: RocksDBConfig {
                    path: dir.path().into(),
                    create: true,
                    ..Default::default()
                },
                prefix_len: 0,
            };
            let db = RocksDB::open::<MetaMergeOp>(&config.rocksdb).unwrap();
            db.put(MetaKey::version_key(), &version, true).unwrap();
            if let Some(value) = &prefix_value {
                db.put(MetaKey::used_size_prefix_len_key(), value, true)
                    .unwrap();
            }
            drop(db);
            assert!(MetaStore::open(&config).is_err());
            config.rocksdb.create = false;
            config.rocksdb.read_only = true;
            assert!(MetaStore::open_for_inspection(&config).is_err());
            let db = RocksDB::open::<MetaMergeOp>(&config.rocksdb).unwrap();
            assert_eq!(
                db.get(MetaKey::version_key()).unwrap().unwrap().as_ref(),
                version
            );
            assert_eq!(
                db.get(MetaKey::used_size_prefix_len_key())
                    .unwrap()
                    .map(|value| value.as_ref().to_vec()),
                prefix_value
            );
        }
    }

    #[test]
    fn test_ordered_ranges_match_logical_byte_order() {
        let (_dir, store) = sync_test_store(2);
        let prefix = [0xff, 0x00];
        let mut ids = Vec::new();
        for marker in [0x80, 0x81, 0xfe, 0xff] {
            ids.push([prefix.as_slice(), &[marker]].concat());
            for byte in [0x00, 0x01, 0x7f, 0x80, 0xff] {
                ids.push([prefix.as_slice(), &[marker, byte]].concat());
                ids.push([prefix.as_slice(), &[marker, byte, 0]].concat());
            }
        }
        ids.push([prefix.as_slice(), &[0x80], &[0; 32]].concat());
        ids.sort();
        for (index, id) in ids.iter().enumerate() {
            let mut batch = MetaBatch::new();
            store
                .add_chunk_mut(
                    id,
                    &ChunkMeta {
                        chunk_ver: index as u32,
                        access_timestamp: AccessTimestamp::new(1, 1),
                        access_count: 1,
                        ..Default::default()
                    },
                    &mut batch,
                )
                .unwrap();
            if index % 2 == 0 {
                store.update_access_timestamp_mut(
                    id,
                    AccessTimestamp::default(),
                    AccessTimestamp::new(10, 10),
                    10,
                    batch.as_write_batch_mut(),
                );
            }
            store.write(batch.finish(), false).unwrap();
        }
        let mut bounds = ids.clone();
        bounds.push([prefix.as_slice(), &[0x82]].concat()); // missing bound
        bounds.push([prefix.as_slice(), &[0xff; 4]].concat());
        for max_count in [0, 1, 2, 128, u64::MAX] {
            let mut ranges = Vec::new();
            let mut expected = Vec::new();
            for begin in &bounds {
                for end in &bounds {
                    ranges.push((begin.as_slice(), end.as_slice(), max_count));
                    expected.push(
                        ids.iter()
                            .filter(|id| begin <= *id && *id < end)
                            .take(max_count.min(ids.len() as u64) as usize)
                            .cloned()
                            .collect::<Vec<_>>(),
                    );
                }
            }
            let results = store.batch_query_chunks(ranges).unwrap();
            assert_eq!(results.len(), expected.len());
            for (chunks, expected_ids) in results.iter().zip(expected) {
                let actual: Vec<_> = chunks.iter().map(|(id, _)| id.to_vec()).collect();
                assert_eq!(actual, expected_ids, "limit {max_count}");
                for (id, meta) in chunks {
                    let index = ids.binary_search(&id.to_vec()).unwrap();
                    assert_eq!(meta.chunk_ver, index as u32);
                    let access = if index % 2 == 0 { 10 } else { 1 };
                    assert_eq!(meta.access_timestamp, AccessTimestamp::new(access, access));
                    assert_eq!(meta.access_count, access);
                }
            }
        }
        // Resume from the immediate successor, including prefix-related IDs.
        let mut begin = [prefix.as_slice(), &[0x80]].concat();
        let end = [prefix.as_slice(), &[0xff; 4]].concat();
        let mut collected = Vec::new();
        loop {
            let page = store.query_chunks(&begin, &end, 2).unwrap();
            if page.is_empty() {
                break;
            }
            begin = page.last().unwrap().0.to_vec();
            begin.push(0);
            collected.extend(page.into_iter().map(|(id, _)| id.to_vec()));
        }
        assert_eq!(collected, ids);
    }

    #[test]
    fn test_query_regions_and_exclusive_split_boundary() {
        let (_dir, store) = sync_test_store(1);
        for id in [
            b"p\x7fa".as_slice(),
            b"p\x7fb",
            b"p\x80",
            b"p\x80a",
            b"p\x80b",
            b"p\x81",
        ] {
            store.add_chunk(id, &ChunkMeta::default(), false).unwrap();
        }
        let ranges = [
            (b"p\x7f".as_slice(), b"p\x80".as_slice(), 10),
            (b"p\x80".as_slice(), b"p\x81".as_slice(), 10),
        ];
        let results = store.batch_query_chunks(ranges).unwrap();
        let ids = |chunks: &Vec<(Bytes, ChunkMeta)>| {
            chunks.iter().map(|(id, _)| id.to_vec()).collect::<Vec<_>>()
        };
        assert_eq!(
            ids(&results[0]),
            vec![b"p\x7fb".to_vec(), b"p\x7fa".to_vec()]
        );
        assert_eq!(
            ids(&results[1]),
            vec![b"p\x80".to_vec(), b"p\x80a".to_vec(), b"p\x80b".to_vec()]
        );
        for max in [0, 1, u64::MAX] {
            for (begin, end) in [
                (b"p\x7f".as_slice(), b"p\x80\0".as_slice()),
                (b"p".as_slice(), b"p\xff".as_slice()),
                (b"p\x80".as_slice(), b"q\x80".as_slice()),
                (b"".as_slice(), b"p".as_slice()),
            ] {
                assert!(matches!(
                    store.query_chunks(begin, end, max),
                    Err(Error::InvalidArg(_))
                ));
                assert!(matches!(
                    store.batch_query_chunks([ranges[0], (begin, end, max)]),
                    Err(Error::InvalidArg(_))
                ));
            }
        }
        assert!(store
            .query_chunks(b"p\x81", b"p\x80", 10)
            .unwrap()
            .is_empty());
        assert!(store
            .query_chunks(b"p\x80", b"p\x80", 10)
            .unwrap()
            .is_empty());
        assert!(store.batch_query_chunks([]).unwrap().is_empty());
        let mut it = store.iterator();
        let exact_prefix = store
            .query_chunks_by_prefix_from_iterator(&mut it, b"p\x80a", 10)
            .unwrap();
        assert_eq!(ids(&exact_prefix), vec![b"p\x80a".to_vec()]);
    }

    #[test]
    fn test_prefix_scan_with_inclusive_lower_bound() {
        let (_dir, store) = sync_test_store(1);
        for id in [
            b"p\x80a".as_slice(),
            b"p\x81",
            b"p\x81a",
            b"p\x81b",
            b"p\x82a",
        ] {
            store.add_chunk(id, &ChunkMeta::default(), false).unwrap();
        }
        let mut it = store.iterator();
        let cases: [(&[u8], &[&[u8]]); 5] = [
            (b"p\x80a", &[b"p\x81", b"p\x81a", b"p\x81b"]),
            (b"p\x81", &[b"p\x81", b"p\x81a", b"p\x81b"]),
            (b"p\x81a", &[b"p\x81a", b"p\x81b"]),
            (b"p\x81a\0", &[b"p\x81b"]),
            (b"p\x82a", &[]),
        ];
        for (start, expected) in cases {
            let cursor = MetaKey::chunk_meta_key(start, 1);
            let chunks = store
                .query_chunk_ids_by_prefix_from_iterator(&mut it, b"p\x81", cursor.as_ref(), 10)
                .unwrap();
            let ids: Vec<_> = chunks.iter().map(|id| id.as_ref()).collect();
            assert_eq!(ids, expected, "start: {start:?}");
        }
    }

    #[test]
    fn test_mixed_region_queries_share_metadata_and_access_snapshot() {
        let (_dir, store) = sync_test_store(1);
        let write_version = |version| {
            let mut batch = MetaBatch::new();
            for id in [b"p\x7fa", b"p\x80a", b"p\x81a"] {
                store
                    .add_chunk_mut(
                        id,
                        &ChunkMeta {
                            chunk_ver: version,
                            ..Default::default()
                        },
                        &mut batch,
                    )
                    .unwrap();
                store.update_access_timestamp_mut(
                    id,
                    AccessTimestamp::default(),
                    AccessTimestamp::new(version + 10, version + 10),
                    version + 10,
                    batch.as_write_batch_mut(),
                );
            }
            store.write(batch.finish(), false).unwrap();
        };
        write_version(1);
        let mut it = store.iterator_with_max_count(10);
        let before = store
            .query_chunks_from_iterator(&mut it, b"p\x80", b"p\x82", 10)
            .unwrap();
        assert_eq!(before.len(), 2);
        write_version(2);
        store
            .add_chunk(b"p\x80b", &ChunkMeta::default(), false)
            .unwrap();
        for (begin, end) in [
            (b"p\x7fa".as_slice(), b"p\x7fa\0".as_slice()),
            (b"p\x80a".as_slice(), b"p\x80a\0".as_slice()),
        ] {
            let point = store
                .query_chunks_from_iterator(&mut it, begin, end, 2)
                .unwrap();
            assert_eq!(point.len(), 1);
            assert_eq!(point[0].1.chunk_ver, 1);
            assert_eq!(point[0].1.access_timestamp, AccessTimestamp::new(11, 11));
            assert_eq!(point[0].1.access_count, 11);
        }
        assert_eq!(
            store
                .query_chunks_from_iterator(&mut it, b"p\x80", b"p\x82", 10)
                .unwrap(),
            before
        );
        let fresh = store
            .batch_query_chunks([(b"p\x80".as_slice(), b"p\x82".as_slice(), 10)])
            .unwrap();
        assert_eq!(fresh[0].len(), 3);
        assert_eq!(fresh[0][0].1.chunk_ver, 2);
        assert_eq!(fresh[0][0].1.access_timestamp, AccessTimestamp::new(12, 12));
        assert_eq!(fresh[0][0].1.access_count, 12);
    }

    #[test]
    fn test_ordered_query_errors() {
        let (_dir, store) = sync_test_store(0);
        store
            .add_chunk(b"\x80a", &ChunkMeta::default(), false)
            .unwrap();
        let bad = MetaKey::chunk_meta_key(b"\x80b", 0);
        store.rocksdb.put(&bad, [], false).unwrap();
        assert!(matches!(
            store.query_chunks(b"\x80", b"\x81", 10),
            Err(Error::SerializationError(_))
        ));
        let mut batch = RocksDB::new_write_batch();
        batch.merge(&bad, []);
        store.write(batch, false).unwrap();
        assert!(matches!(
            store.query_chunks(b"\x80", b"\x81", 10),
            Err(Error::RocksDBError(_))
        ));
        store
            .add_chunk(b"\x80b", &ChunkMeta::default(), false)
            .unwrap();
        let mut batch = RocksDB::new_write_batch();
        batch.merge(MetaKey::access_timestamp_key(b"\x80b", 0), []);
        store.write(batch, false).unwrap();
        assert!(matches!(
            store.query_chunks(b"\x80", b"\x81", 10),
            Err(Error::RocksDBError(_))
        ));
    }

    #[test]
    fn test_batch_query_point_reads_binary_ids() {
        let (_dir, store) = sync_test_store(0);
        let ids: &[&[u8]] = &[
            b"",
            b"\0",
            b"\0\0",
            b"\0\xff",
            b"\xff",
            b"\xff\0",
            b"\xff\xff",
        ];
        for (index, id) in ids.iter().enumerate() {
            let meta = ChunkMeta {
                chunk_ver: index as u32,
                ..Default::default()
            };
            store.add_chunk(id, &meta, false).unwrap();
        }
        let ends: Vec<_> = ids.iter().map(|id| [*id, &[0]].concat()).collect();
        for max_count in [0, 1, 2, 128, u64::MAX] {
            let results = store
                .batch_query_chunks(
                    ids.iter()
                        .zip(&ends)
                        .map(|(id, end)| (*id, end.as_slice(), max_count)),
                )
                .unwrap();
            for (index, chunks) in results.iter().enumerate() {
                assert_eq!(
                    chunks.len(),
                    usize::from(max_count > 0),
                    "limit {max_count}"
                );
                if max_count > 0 {
                    assert_eq!(chunks[0].0.as_ref(), ids[index]);
                    assert_eq!(chunks[0].1.chunk_ver, index as u32);
                }
                assert_eq!(
                    store
                        .query_chunks(ids[index], &ends[index], max_count)
                        .unwrap(),
                    *chunks
                );
            }
        }

        // A seek can land on an extension of a missing key; that is not a hit.
        store
            .add_chunk(b"missing\0", &ChunkMeta::default(), false)
            .unwrap();
        for max_count in [0, 1, 2, 128, u64::MAX] {
            let results = store
                .batch_query_chunks([(b"missing".as_slice(), b"missing\0".as_slice(), max_count)])
                .unwrap();
            assert!(results[0].is_empty());
            assert!(store
                .query_chunks(b"missing", b"missing\0", max_count)
                .unwrap()
                .is_empty());
        }
    }

    #[test]
    fn test_point_and_range_reads_share_iterator_snapshot() {
        let (_dir, store) = sync_test_store(0);
        let write_version = |version| {
            let mut batch = MetaBatch::new();
            for id in [b"c1", b"c2"] {
                store
                    .add_chunk_mut(
                        id,
                        &ChunkMeta {
                            chunk_ver: version,
                            access_timestamp: AccessTimestamp::new(version, version),
                            access_count: version,
                            ..Default::default()
                        },
                        &mut batch,
                    )
                    .unwrap();
                store.update_access_timestamp_mut(
                    id,
                    AccessTimestamp::default(),
                    AccessTimestamp::new(version + 10, version + 10),
                    version + 10,
                    batch.as_write_batch_mut(),
                );
            }
            store.write(batch.finish(), false).unwrap();
        };
        write_version(1);
        let mut it = store.iterator_with_max_count(10);
        let before = store
            .query_chunks_from_iterator(&mut it, b"c", b"d", 10)
            .unwrap();
        assert_eq!(before.len(), 2);
        assert_eq!(before[1].1.access_timestamp, AccessTimestamp::new(11, 11));
        assert_eq!(before[1].1.access_count, 11);

        write_version(2);
        store
            .add_chunk(b"c3", &ChunkMeta::default(), false)
            .unwrap();
        for max_count in [1, 2, u64::MAX] {
            let point = store
                .query_chunks_from_iterator(&mut it, b"c1", b"c1\0", max_count)
                .unwrap();
            assert_eq!(point, before[1..]);
            assert!(store
                .query_chunks_from_iterator(&mut it, b"c3", b"c3\0", max_count)
                .unwrap()
                .is_empty());
            assert_eq!(
                store
                    .query_chunks_from_iterator(&mut it, b"c", b"d", 10)
                    .unwrap(),
                before
            );
        }

        let fresh = store
            .batch_query_chunks([(b"c1".as_slice(), b"c1\0".as_slice(), 2)])
            .unwrap();
        assert_eq!(fresh[0][0].1.chunk_ver, 2);
        assert_eq!(fresh[0][0].1.access_timestamp, AccessTimestamp::new(12, 12));
        assert_eq!(fresh[0][0].1.access_count, 12);
    }

    #[test]
    fn test_batch_query_point_read_errors() {
        let (_dir, store) = sync_test_store(0);
        let range = [(b"bad".as_slice(), b"bad\0".as_slice(), 2)];
        store
            .rocksdb
            .put(MetaKey::chunk_meta_key(b"bad", 0), [], false)
            .unwrap();
        assert!(matches!(
            store.batch_query_chunks(range),
            Err(Error::SerializationError(_))
        ));
        assert!(store
            .batch_query_chunks([(range[0].0, range[0].1, 0)])
            .unwrap()[0]
            .is_empty());

        // Unsupported merges make the iterator invalid with an error, not a miss.
        let mut batch = RocksDB::new_write_batch();
        batch.merge(MetaKey::chunk_meta_key(b"bad", 0), []);
        store.write(batch, false).unwrap();
        assert!(matches!(
            store.batch_query_chunks(range),
            Err(Error::RocksDBError(_))
        ));

        store
            .add_chunk(b"bad", &ChunkMeta::default(), false)
            .unwrap();
        let mut batch = RocksDB::new_write_batch();
        batch.merge(MetaKey::access_timestamp_key(b"bad", 0), []);
        store.write(batch, false).unwrap();
        assert!(matches!(
            store.batch_query_chunks(range),
            Err(Error::RocksDBError(_))
        ));
    }

    #[test]
    fn test_meta_get_set() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        let group_id = GroupId::default();
        let mut chunk_meta = ChunkMeta::default();
        for i in 0..128u32 {
            chunk_meta.pos = Position::new(group_id, 2 * i as u8);
            meta_store
                .add_chunk(&i.to_be_bytes(), &chunk_meta, false)
                .unwrap();
        }

        let vec = meta_store
            .query_chunks(10u32.to_be_bytes(), 20u32.to_be_bytes(), 30)
            .unwrap();
        assert_eq!(vec.len(), 10);
        assert_eq!(vec.first().unwrap().0.as_ref(), &19u32.to_be_bytes());
        assert_eq!(vec.last().unwrap().0.as_ref(), &10u32.to_be_bytes());

        let vec = meta_store
            .query_chunks(80u32.to_be_bytes(), 100u32.to_be_bytes(), 30)
            .unwrap();
        assert_eq!(vec.len(), 20);

        let mut it = meta_store.iterator();
        let mut count = 0;
        it.iterate(MetaKey::group_bits_key_prefix(), |_key, value| {
            count += 1;
            let bits = GroupState::from(value)?;
            assert_eq!(bits.count(), 128);
            for i in 0..128 {
                assert!(bits.check(i * 2));
                assert!(!bits.check(i * 2 + 1));
            }
            Ok(())
        })
        .unwrap();
        assert_eq!(count, 1);

        for i in 0..128u32 {
            chunk_meta.pos = Position::new(group_id, 1 + 2 * i as u8);
            meta_store
                .add_chunk(&i.to_be_bytes(), &chunk_meta, false)
                .unwrap();
        }

        let mut it = meta_store.iterator();
        let mut count = 0;
        it.iterate(MetaKey::group_bits_key_prefix(), |_key, value| {
            count += 1;
            let bits = GroupState::from(value)?;
            assert_eq!(bits.count(), 256);
            assert!(bits.is_full());
            Ok(())
        })
        .unwrap();
        assert_eq!(count, 1);
    }

    #[test]
    fn test_meta_store_open_failed() {
        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: "/proc/test".into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        assert!(MetaStore::open(&config).is_err());
    }

    #[test]
    fn test_meta_store_update_used_size() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            prefix_len: 4,
        };

        let meta_store = MetaStore::open(&config).unwrap();

        let chunk_id = [0, 1, 2, 3];
        let group_id = GroupId::default();
        let chunk_meta = ChunkMeta {
            pos: Position::new(group_id, 0_u8),
            ..Default::default()
        };
        meta_store
            .add_chunk(&chunk_id[..3], &chunk_meta, false)
            .unwrap_err();
        meta_store.add_chunk(&chunk_id, &chunk_meta, false).unwrap();

        meta_store.query_used_size(&chunk_id[..3]).unwrap_err();
        assert_eq!(
            meta_store.query_used_size(&chunk_id).unwrap(),
            CHUNK_SIZE_NORMAL
        );
        assert_eq!(meta_store.query_used_size(&0u32.to_le_bytes()).unwrap(), 0);

        meta_store
            .query_chunks_by_timestamp(&0u32.to_le_bytes(), 0, u64::MAX, None, u64::MAX)
            .unwrap();

        meta_store.remove(&chunk_id, &chunk_meta, false).unwrap();
        assert_eq!(meta_store.query_used_size(&chunk_id).unwrap(), 0);

        let key = MetaKey::used_size_key(&chunk_id);
        meta_store.rocksdb.put(key, [], false).unwrap();
        meta_store.query_used_size(&chunk_id).unwrap_err();

        meta_store
            .rocksdb
            .put(MetaKey::used_size_prefix_len_key(), [233], false)
            .unwrap();
        drop(meta_store);
        assert!(MetaStore::open(&config).is_err());
    }

    #[test]
    fn test_meta_store_rejects_prefix_len_change_without_changing_used_size() {
        let dir = tempfile::tempdir().unwrap();

        let mut config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            prefix_len: 0,
        };

        const N: u64 = 1024;
        let start = ChunkMeta::now();
        let meta_store = MetaStore::open(&config).unwrap();
        for i in 0..N {
            let chunk_id = i.to_le_bytes();
            let id = i as u8;
            let chunk_size = if id.is_multiple_of(2) {
                CHUNK_SIZE_NORMAL
            } else {
                CHUNK_SIZE_SMALL
            };

            let pos = Position::new(GroupId::new(chunk_size, 0, 0), id);
            let meta = ChunkMeta {
                pos,
                ..Default::default()
            };
            meta_store.add_chunk(&chunk_id, &meta, false).unwrap();
        }

        let size = meta_store.query_used_size(&[]).unwrap();
        assert_eq!(size, N / 2 * (CHUNK_SIZE_NORMAL.0 + CHUNK_SIZE_SMALL.0));

        let mut write_batch = RocksDB::new_write_batch();
        write_batch.put("m", "m");
        meta_store.write(write_batch, false).unwrap();

        let end = ChunkMeta::now();
        let vec = meta_store
            .query_chunks_by_timestamp(&[], 0, start, None, u64::MAX)
            .unwrap();
        assert!(vec.is_empty());
        let vec = meta_store
            .query_chunks_by_timestamp(&[], start, end + 1, None, u64::MAX)
            .unwrap();
        assert_eq!(vec.len(), N as usize);

        drop(meta_store);

        config.prefix_len = 1;
        assert!(matches!(
            MetaStore::open(&config),
            Err(Error::InvalidArg(_))
        ));
        config.prefix_len = 0;
        let meta_store = MetaStore::open(&config).unwrap();
        assert_eq!(meta_store.query_used_size(&[]).unwrap(), size);

        for i in 0..N {
            let chunk_id = i.to_le_bytes();
            let meta = meta_store.get_chunk_meta(&chunk_id).unwrap().unwrap();
            meta_store.remove(&chunk_id, &meta, false).unwrap();
        }
        assert_eq!(meta_store.query_used_size(&[]).unwrap(), 0);

        drop(meta_store);
        config.prefix_len = 0;
        let meta_store = MetaStore::open(&config).unwrap();
        let size = meta_store.query_used_size(&[]).unwrap();
        assert_eq!(size, 0);
    }

    #[test]
    fn test_meta_store_dirty_chunks() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        // Initially no dirty chunks.
        assert_eq!(meta_store.count_dirty_chunks().unwrap(), 0);
        assert!(meta_store.query_dirty_chunks().unwrap().is_empty());

        // Add some dirty chunks.
        let mut write_batch = RocksDB::new_write_batch();
        meta_store.add_dirty_chunk_mut(b"chunk1", &mut write_batch);
        meta_store.add_dirty_chunk_mut(b"chunk2", &mut write_batch);
        meta_store.add_dirty_chunk_mut(b"chunk3", &mut write_batch);
        meta_store.write(write_batch, true).unwrap();

        // Verify count and query.
        assert_eq!(meta_store.count_dirty_chunks().unwrap(), 3);
        let dirty_chunks = meta_store.query_dirty_chunks().unwrap();
        assert_eq!(dirty_chunks.len(), 3);
        assert!(dirty_chunks.iter().any(|c| c.as_slice() == b"chunk1"));
        assert!(dirty_chunks.iter().any(|c| c.as_slice() == b"chunk2"));
        assert!(dirty_chunks.iter().any(|c| c.as_slice() == b"chunk3"));

        // Remove some dirty chunks.
        let mut write_batch = RocksDB::new_write_batch();
        write_batch.delete(MetaKey::dirty_chunk_epoch_key(1, b"chunk2"));
        meta_store.write(write_batch, true).unwrap();

        // Verify count and query.
        assert_eq!(meta_store.count_dirty_chunks().unwrap(), 2);
        let dirty_chunks = meta_store.query_dirty_chunks().unwrap();
        assert_eq!(dirty_chunks.len(), 2);
        assert!(dirty_chunks.iter().any(|c| c.as_slice() == b"chunk1"));
        assert!(dirty_chunks.iter().any(|c| c.as_slice() == b"chunk3"));
        assert!(!dirty_chunks.iter().any(|c| c.as_slice() == b"chunk2"));

        // Remove all remaining dirty chunks.
        let mut write_batch = RocksDB::new_write_batch();
        write_batch.delete(MetaKey::dirty_chunk_epoch_key(1, b"chunk1"));
        write_batch.delete(MetaKey::dirty_chunk_epoch_key(1, b"chunk3"));
        meta_store.write(write_batch, true).unwrap();

        // Verify empty.
        assert_eq!(meta_store.count_dirty_chunks().unwrap(), 0);
        assert!(meta_store.query_dirty_chunks().unwrap().is_empty());
    }

    #[test]
    fn test_meta_store_access_timestamp() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        let chunk_id = b"ats_chunk";

        // No access_timestamp stored initially.
        assert_eq!(
            meta_store.get_access_timestamp(chunk_id).unwrap(),
            (AccessTimestamp::default(), 0)
        );

        // Write an access_timestamp with access_count = 1.
        let ts = AccessTimestamp::new(100, 200);
        let mut write_batch = RocksDB::new_write_batch();
        meta_store.update_access_timestamp_mut(
            chunk_id,
            AccessTimestamp::default(),
            ts,
            1,
            &mut write_batch,
        );
        meta_store.write(write_batch, false).unwrap();

        assert_eq!(meta_store.get_access_timestamp(chunk_id).unwrap(), (ts, 1));

        // Add a chunk with access_timestamp in meta = AccessTimestamp::new(50, 50).
        let meta_ts = AccessTimestamp::new(50, 50);
        let chunk_meta = ChunkMeta {
            chunk_ver: 1,
            access_timestamp: meta_ts,
            ..Default::default()
        };
        meta_store.add_chunk(chunk_id, &chunk_meta, false).unwrap();

        // get_chunk_meta should return max(meta_ts, ts) = ts (100,200 > 50,50).
        let loaded = meta_store.get_chunk_meta(chunk_id).unwrap().unwrap();
        assert_eq!(loaded.access_timestamp, ts);
        assert_eq!(loaded.access_count, 1);

        // Update separate prefix to a smaller value; max should still be from the larger one.
        let small_ts = AccessTimestamp::new(30, 30);
        let mut write_batch = RocksDB::new_write_batch();
        meta_store.update_access_timestamp_mut(chunk_id, ts, small_ts, 2, &mut write_batch);
        meta_store.write(write_batch, false).unwrap();
        let loaded = meta_store.get_chunk_meta(chunk_id).unwrap().unwrap();
        assert_eq!(loaded.access_timestamp, meta_ts); // max(50,50 vs 30,30) = (50,50)
        assert_eq!(loaded.access_count, 2); // max(0, 2) = 2

        // Remove chunk should clean up the access_timestamp key.
        meta_store.remove(chunk_id, &loaded, false).unwrap();
        assert_eq!(
            meta_store.get_access_timestamp(chunk_id).unwrap(),
            (AccessTimestamp::default(), 0)
        );
    }

    #[test]
    fn test_meta_store_load_access_timestamps() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        // Set up access_timestamps for several chunk IDs.
        let ts1 = AccessTimestamp::new(100, 50);
        let ts2 = AccessTimestamp::new(200, 100);
        let mut write_batch = RocksDB::new_write_batch();
        meta_store.update_access_timestamp_mut(
            b"c1",
            AccessTimestamp::default(),
            ts1,
            3,
            &mut write_batch,
        );
        meta_store.update_access_timestamp_mut(
            b"c2",
            AccessTimestamp::default(),
            ts2,
            5,
            &mut write_batch,
        );
        meta_store.write(write_batch, false).unwrap();

        // Prepare chunk list in the same order as produced by query_chunks_from_iterator_impl
        // (ascending encoded key order = descending chunk_id order: c3, c2, c1).
        let big_ts = AccessTimestamp::new(300, 300);
        let small_ts = AccessTimestamp::new(50, 25);
        let chunks = vec![
            (
                Bytes::from(b"c3".as_slice()),
                ChunkMeta {
                    access_timestamp: AccessTimestamp::default(),
                    ..Default::default()
                },
            ),
            (
                Bytes::from(b"c2".as_slice()),
                ChunkMeta {
                    access_timestamp: big_ts,
                    access_count: 10,
                    ..Default::default()
                },
            ),
            (
                Bytes::from(b"c1".as_slice()),
                ChunkMeta {
                    access_timestamp: small_ts,
                    access_count: 1,
                    ..Default::default()
                },
            ),
        ];

        let mut it = meta_store.iterator();
        let chunks = meta_store.load_access_timestamps(chunks, &mut it).unwrap();

        // c3: max(default, default) = default (no stored value)
        assert_eq!(chunks[0].1.access_timestamp, AccessTimestamp::default());
        assert_eq!(chunks[0].1.access_count, 0);
        // c2: max(big_ts, ts2) = big_ts (300,300 > 200,100); max(10, 5) = 10
        assert_eq!(chunks[1].1.access_timestamp, big_ts);
        assert_eq!(chunks[1].1.access_count, 10);
        // c1: max(small_ts, ts1) = ts1 (100,50 > 50,25); max(1, 3) = 3
        assert_eq!(chunks[2].1.access_timestamp, ts1);
        assert_eq!(chunks[2].1.access_count, 3);
    }

    #[test]
    fn test_upgrade_etag_to_checksum() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        // Insert chunks with random (non-checksum-derived) ETags to simulate V1 data.
        let chunks: Vec<(Vec<u8>, ChunkMeta)> = (0..5u32)
            .map(|i| {
                let chunk_id = format!("chunk_{i}").into_bytes();
                let checksum = 1000 + i;
                let meta = ChunkMeta {
                    chunk_ver: 1,
                    checksum,
                    etag: ETag::from(((i as u64) * 0xDEAD).to_le_bytes().as_slice()),
                    ..Default::default()
                };
                (chunk_id, meta)
            })
            .collect();

        for (id, meta) in &chunks {
            meta_store.add_chunk(id, meta, false).unwrap();
        }

        // Verify ETags are the old random values before upgrade.
        for (id, original) in &chunks {
            let loaded = meta_store.get_chunk_meta(id).unwrap().unwrap();
            assert_eq!(loaded.etag, original.etag);
            assert_ne!(
                loaded.etag,
                ETag::from(original.checksum.to_le_bytes().as_slice()),
                "etag should not yet equal checksum-derived value"
            );
        }

        // Run the upgrade.
        let count = meta_store.upgrade_etag_to_checksum().unwrap();
        assert_eq!(count, 5);

        // Verify every chunk's ETag is now derived from its checksum.
        for (id, original) in &chunks {
            let loaded = meta_store.get_chunk_meta(id).unwrap().unwrap();
            let expected_etag = ETag::from(original.checksum.to_le_bytes().as_slice());
            assert_eq!(loaded.etag, expected_etag);
            // All other fields must be preserved.
            assert_eq!(loaded.checksum, original.checksum);
            assert_eq!(loaded.chunk_ver, original.chunk_ver);
        }
    }

    #[test]
    fn test_upgrade_etag_to_checksum_idempotent() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        let chunk_id = b"idem_chunk";
        let checksum = 42u32;
        let meta = ChunkMeta {
            chunk_ver: 7,
            checksum,
            etag: ETag::from(0xCAFEu64.to_le_bytes().as_slice()),
            ..Default::default()
        };
        meta_store.add_chunk(chunk_id, &meta, false).unwrap();

        // Run upgrade twice — the second call must produce the same result.
        let count1 = meta_store.upgrade_etag_to_checksum().unwrap();
        assert_eq!(count1, 1);
        let after_first = meta_store.get_chunk_meta(chunk_id).unwrap().unwrap();

        let count2 = meta_store.upgrade_etag_to_checksum().unwrap();
        assert_eq!(count2, 1);
        let after_second = meta_store.get_chunk_meta(chunk_id).unwrap().unwrap();

        assert_eq!(after_first, after_second);
        assert_eq!(
            after_second.etag,
            ETag::from(checksum.to_le_bytes().as_slice())
        );
    }

    #[test]
    fn test_upgrade_etag_to_checksum_empty() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        // No chunks — upgrade should succeed with count 0.
        let count = meta_store.upgrade_etag_to_checksum().unwrap();
        assert_eq!(count, 0);
    }

    #[test]
    fn test_upgrade_etag_to_checksum_batching() {
        let dir = tempfile::tempdir().unwrap();

        let config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = MetaStore::open(&config).unwrap();

        // Insert more than 16 MiB of metadata to exercise the intermediate flush path.
        const N: u32 = 5_000;
        for i in 0..N {
            let chunk_id = i.to_be_bytes();
            let meta = ChunkMeta {
                checksum: i.wrapping_mul(7),
                etag: ETag::from(0xFFu64.to_le_bytes().as_slice()),
                inline_data: Some(vec![0; 4096].into()),
                ..Default::default()
            };
            meta_store.add_chunk(&chunk_id, &meta, false).unwrap();
        }

        let count = meta_store.upgrade_etag_to_checksum().unwrap();
        assert_eq!(count, N as u64);

        // Spot-check a few entries.
        for i in [0u32, 1, 100, N / 2, N - 1] {
            let loaded = meta_store
                .get_chunk_meta(&i.to_be_bytes())
                .unwrap()
                .unwrap();
            let expected_etag = ETag::from(i.wrapping_mul(7).to_le_bytes().as_slice());
            assert_eq!(loaded.etag, expected_etag);
        }
    }
}
