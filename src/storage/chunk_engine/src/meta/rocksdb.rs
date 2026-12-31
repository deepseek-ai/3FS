use crate::{Error, Result, RocksDBHistogramCountMicros, Size};
use serde::Deserialize;
use std::path::PathBuf;
use std::sync::Mutex;

use sfzhou_rocksdb::{
    properties,
    statistics::{Histogram, StatsLevel as RocksdbStatsLevel, Ticker},
    BlockBasedOptions, Cache, DBRawIterator, DBRecoveryMode, Options, ReadOptions, WriteOptions,
    DB,
};
pub use sfzhou_rocksdb::{DBPinnableSlice, WriteBatch, WriteBatchIterator};

#[derive(Debug, Clone)]
pub struct RocksDBConfig {
    pub path: PathBuf,
    pub create: bool,
    pub read_only: bool,
    pub use_direct_io_for_wal: bool,
    pub use_direct_reads: bool,
    pub max_background_jobs: u32,
    /// Size of the RocksDB block cache in bytes. 0 means no custom block cache
    /// (RocksDB will use its built-in 32 MiB default).
    pub block_cache_size: u64,
    /// Statistics level to open the DB with.
    pub stats_level: StatsLevel,
}

impl Default for RocksDBConfig {
    fn default() -> Self {
        Self {
            path: Default::default(),
            create: Default::default(),
            read_only: Default::default(),
            use_direct_io_for_wal: false,
            use_direct_reads: false,
            max_background_jobs: 8,
            block_cache_size: 0,
            stats_level: StatsLevel::default(),
        }
    }
}

/// RocksDB statistics level, named and numbered as in the C++ `StatsLevel`.
///
/// `kExceptHistogramOrTimers` (1) is absent because the rocksdb crate cannot select it.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Deserialize)]
#[serde(try_from = "u8")]
#[repr(u8)]
pub enum StatsLevel {
    /// Record nothing.
    DisableAll = 0,
    #[default]
    ExceptTimers = 2,
    /// Record every statistic except time spent inside mutex locks and time spent on
    /// compression.
    ExceptDetailedTimers = 3,
    /// Record every statistic except the ones that read the clock inside the mutex lock.
    ExceptTimeForMutex = 4,
    /// Record every statistic, including the ones that read the clock inside the mutex
    /// lock.
    All = 5,
}

impl StatsLevel {
    /// The crate variant carrying this level's discriminant.
    ///
    /// The crate passes the discriminant to C unchanged, so the variant is chosen by
    /// number rather than by name. Its names are offset from C's, e.g. our `ExceptTimers`
    /// is 2, which the crate calls `ExceptHistogramOrTimers`.
    fn to_crate(self) -> RocksdbStatsLevel {
        // A crate upgrade that renumbers its variants must break the build here rather
        // than silently open the DB with a different level.
        static_assertions::const_assert_eq!(
            StatsLevel::DisableAll as i32,
            RocksdbStatsLevel::DisableAll as i32
        );
        static_assertions::const_assert_eq!(
            StatsLevel::ExceptTimers as i32,
            RocksdbStatsLevel::ExceptHistogramOrTimers as i32
        );
        static_assertions::const_assert_eq!(
            StatsLevel::ExceptDetailedTimers as i32,
            RocksdbStatsLevel::ExceptTimers as i32
        );
        static_assertions::const_assert_eq!(
            StatsLevel::ExceptTimeForMutex as i32,
            RocksdbStatsLevel::ExceptDetailedTimers as i32
        );
        static_assertions::const_assert_eq!(
            StatsLevel::All as i32,
            RocksdbStatsLevel::ExceptTimeForMutex as i32
        );

        match self {
            StatsLevel::DisableAll => RocksdbStatsLevel::DisableAll,
            StatsLevel::ExceptTimers => RocksdbStatsLevel::ExceptHistogramOrTimers,
            StatsLevel::ExceptDetailedTimers => RocksdbStatsLevel::ExceptTimers,
            StatsLevel::ExceptTimeForMutex => RocksdbStatsLevel::ExceptDetailedTimers,
            StatsLevel::All => RocksdbStatsLevel::ExceptTimeForMutex,
        }
    }
}

impl TryFrom<u8> for StatsLevel {
    type Error = Error;

    fn try_from(level: u8) -> Result<Self> {
        Ok(match level {
            0 => StatsLevel::DisableAll,
            2 => StatsLevel::ExceptTimers,
            3 => StatsLevel::ExceptDetailedTimers,
            4 => StatsLevel::ExceptTimeForMutex,
            5 => StatsLevel::All,
            _ => {
                return Err(Error::InvalidArg(format!(
                    "rocksdb stats level {level} is not supported"
                )))
            }
        })
    }
}

pub struct RocksDB {
    db: DB,
    // Retain access to the Statistics instance shared with the opened DB.
    db_options: Options,
    db_get_baseline: Mutex<RocksDBHistogramCountMicros>,
    db_seek_baseline: Mutex<RocksDBHistogramCountMicros>,
    block_cache_hit_baseline: Mutex<u64>,
    block_cache_miss_baseline: Mutex<u64>,
    db_write_bytes_baseline: Mutex<u64>,
    db_write_baseline: Mutex<RocksDBHistogramCountMicros>,
    wal_sync_baseline: Mutex<RocksDBHistogramCountMicros>,
    flush_write_bytes_baseline: Mutex<u64>,
    compaction_write_bytes_baseline: Mutex<u64>,
    stall_micros_baseline: Mutex<u64>,
    write_options: [WriteOptions; 2], // 0 for non-sync, 1 for sync.
    use_direct_reads: bool,
}

pub trait MergeOp {
    fn full_merge<'a>(
        key: &[u8],
        value: Option<&[u8]>,
        operands: impl Iterator<Item = &'a [u8]>,
    ) -> Option<Vec<u8>>;

    fn partial_merge<'a>(key: &[u8], operands: impl Iterator<Item = &'a [u8]>) -> Option<Vec<u8>>;
}

impl RocksDB {
    pub fn open<T: MergeOp + 'static>(config: &RocksDBConfig) -> Result<Self> {
        let mut db_options = Options::default();
        db_options.create_if_missing(config.create);
        // Same mode as KVStore. The default, PointInTime, drops a corrupt record and all records
        // after it, and the open succeeds.
        db_options.set_wal_recovery_mode(DBRecoveryMode::TolerateCorruptedTailRecords);
        db_options.set_merge_operator(
            "merge",
            |key, value, operands| T::full_merge(key, value, operands.iter()),
            |key, _value, operands| T::partial_merge(key, operands.iter()),
        );
        db_options.set_use_direct_io_for_flush_and_compaction(true);
        db_options.set_use_direct_io_for_wal(config.use_direct_io_for_wal);
        db_options.set_use_direct_reads(config.use_direct_reads);
        db_options.set_max_background_jobs(std::cmp::max(config.max_background_jobs as i32, 8));
        db_options.enable_statistics();
        db_options.set_statistics_level(config.stats_level.to_crate());

        // // All keys in this DB use a 1-byte prefix to distinguish data types (chunk_meta,
        // // group_bits, pos_to_chunk, etc.). Setting a prefix extractor enables prefix bloom
        // // filters, which allows iterators to skip irrelevant SST blocks during prefix seeks.
        // db_options.set_prefix_extractor(SliceTransform::create_fixed_prefix(1));
        // db_options.set_memtable_prefix_bloom_ratio(0.1);

        let mut table_options = BlockBasedOptions::default();
        table_options.set_bloom_filter(10.0, true);

        if config.block_cache_size > 0 {
            let block_cache = Cache::new_lru_cache(config.block_cache_size as usize);
            table_options.set_block_cache(&block_cache);
            table_options.set_cache_index_and_filter_blocks(true);
            table_options.set_pin_l0_filter_and_index_blocks_in_cache(true);
        }

        db_options.set_block_based_table_factory(&table_options);

        let db = if config.read_only {
            DB::open_for_read_only(&db_options, &config.path, false)
        } else {
            DB::open(&db_options, &config.path)
        }
        .map_err(|err| Error::RocksDBError(format!("open rocksdb fail: {err:?}")))?;

        let mut sync_write_options = WriteOptions::new();
        sync_write_options.set_sync(true);

        Ok(Self {
            db,
            db_options,
            db_get_baseline: Mutex::new(RocksDBHistogramCountMicros::default()),
            db_seek_baseline: Mutex::new(RocksDBHistogramCountMicros::default()),
            block_cache_hit_baseline: Mutex::new(0),
            block_cache_miss_baseline: Mutex::new(0),
            db_write_bytes_baseline: Mutex::new(0),
            db_write_baseline: Mutex::new(RocksDBHistogramCountMicros::default()),
            wal_sync_baseline: Mutex::new(RocksDBHistogramCountMicros::default()),
            flush_write_bytes_baseline: Mutex::new(0),
            compaction_write_bytes_baseline: Mutex::new(0),
            stall_micros_baseline: Mutex::new(0),
            write_options: [WriteOptions::new(), sync_write_options],
            use_direct_reads: config.use_direct_reads,
        })
    }

    fn take_histogram_count_micros(
        &self,
        histogram: Histogram,
        baseline: &Mutex<RocksDBHistogramCountMicros>,
    ) -> RocksDBHistogramCountMicros {
        let mut previous = baseline.lock().unwrap();
        let data = self.db_options.get_histogram_data(histogram);
        let current = RocksDBHistogramCountMicros {
            count: data.count(),
            total_us: data.sum(),
        };
        // `HistogramStat::Add` updates a histogram with a plain load and store, so
        // concurrent writers can move the totals backwards; clamp instead of wrapping.
        let delta = RocksDBHistogramCountMicros {
            count: current.count.saturating_sub(previous.count),
            total_us: current.total_us.saturating_sub(previous.total_us),
        };
        // Store the sample even when it moved backwards. Keeping the higher value would
        // avoid counting the recovery twice, but a real counter wrap or statistics reset
        // would then pin the baseline forever and silence the metric.
        *previous = current;
        delta
    }

    /// `rocksdb.db.get.micros` since the previous sample.
    ///
    /// The count is the number of point lookups (`get_pinned` included); iterator scans are
    /// not included. Empty below `kExceptDetailedTimers`. The first sample covers lookups
    /// since open.
    pub fn take_db_get_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_histogram_count_micros(Histogram::DbGet, &self.db_get_baseline)
    }

    /// `rocksdb.db.seek.micros` since the previous sample.
    ///
    /// The count is the number of timed keyed seeks (`Seek` and `SeekForPrev`); `Next` does
    /// not contribute. Empty below `kExceptDetailedTimers`. The first sample covers seeks
    /// since open.
    pub fn take_db_seek_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_histogram_count_micros(Histogram::DbSeek, &self.db_seek_baseline)
    }

    /// `rocksdb.block.cache.hit` since the previous sample.
    ///
    /// Total block cache hits, for example data blocks, index and filter blocks, and
    /// compression dictionaries. Index and filter blocks are cached only when
    /// `cache_index_and_filter_blocks` is enabled. The first sample covers hits since open.
    pub fn take_block_cache_hit_count(&self) -> u64 {
        let mut previous = self.block_cache_hit_baseline.lock().unwrap();
        let current = self.db_options.get_ticker_count(Ticker::BlockCacheHit);
        let delta = current.wrapping_sub(*previous);
        *previous = current;
        delta
    }

    /// `rocksdb.block.cache.miss` since the previous sample.
    ///
    /// Total block cache misses. A miss may still be served from the page cache, so it does
    /// not imply a disk read. The first sample covers misses since open.
    pub fn take_block_cache_miss_count(&self) -> u64 {
        let mut previous = self.block_cache_miss_baseline.lock().unwrap();
        let current = self.db_options.get_ticker_count(Ticker::BlockCacheMiss);
        let delta = current.wrapping_sub(*previous);
        *previous = current;
        delta
    }

    /// `rocksdb.bytes.written` since the previous sample.
    ///
    /// The batch bytes of every write this DB applies, not only the commits. Divided by the
    /// count from `take_db_write_count_micros` it gives the mean bytes per write. The first
    /// sample covers writes since open.
    pub fn take_db_write_bytes(&self) -> u64 {
        let mut previous = self.db_write_bytes_baseline.lock().unwrap();
        let current = self.db_options.get_ticker_count(Ticker::BytesWritten);
        let delta = current.wrapping_sub(*previous);
        *previous = current;
        delta
    }

    /// `rocksdb.db.write.micros` since the previous sample.
    ///
    /// One entry per `DB::Write` call, covering the whole call including the WAL sync.
    /// Every writer of this DB counts, so it differs from `RocksDBMetrics::update_latency`,
    /// which times only the engine's own foreground persist and commit batches. The first
    /// sample covers calls since open.
    pub fn take_db_write_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_histogram_count_micros(Histogram::DbWrite, &self.db_write_baseline)
    }

    /// `rocksdb.wal.file.sync.micros` since the previous sample.
    ///
    /// One entry per WAL sync, so the count is the number of syncs rather than the number of
    /// writers. The first sample covers syncs since open.
    pub fn take_wal_sync_count_micros(&self) -> RocksDBHistogramCountMicros {
        self.take_histogram_count_micros(Histogram::WalFileSyncMicros, &self.wal_sync_baseline)
    }

    /// Memtables waiting to be flushed, current value.
    ///
    /// Writers stop adding new memtables once this reaches
    /// `max_write_buffer_number`.
    pub fn immutable_memtable_count(&self) -> u64 {
        self.db
            .property_int_value(properties::NUM_IMMUTABLE_MEM_TABLE)
            .ok()
            .flatten()
            .unwrap_or(0)
    }

    /// Flush write bytes published since the previous flush sample.
    ///
    /// Reported at job completion, so short-interval rates can be uneven. The first sample
    /// covers writes since open. Sampling and baseline updates are serialized independently
    /// of compaction sampling, and the RocksDB counter is not reset.
    pub fn take_flush_write_bytes(&self) -> u64 {
        let mut previous = self.flush_write_bytes_baseline.lock().unwrap();
        let current = self.db_options.get_ticker_count(Ticker::FlushWriteBytes);
        let delta = current.wrapping_sub(*previous);
        *previous = current;
        delta
    }

    /// Files in level 0, current value.
    ///
    /// Each flush produces one file, and L0 files have overlapping key ranges, so every
    /// point lookup and prefix seek visits all of them. This is the read amplification
    /// that compaction has not absorbed yet.
    pub fn level0_file_count(&self) -> u64 {
        self.db
            .property_int_value(properties::num_files_at_level(0))
            .ok()
            .flatten()
            .unwrap_or(0)
    }

    /// Compaction write bytes published since the previous compaction sample.
    ///
    /// Both automatic and manual compactions count. The counter excludes the WAL and the
    /// engine's chunk files. The first sample covers writes since open. Sampling and baseline
    /// updates are serialized, so concurrent callers cannot count the same bytes twice or move
    /// the baseline backwards. Does not consume pending flush bytes or reset the RocksDB
    /// counter.
    pub fn take_compaction_write_bytes(&self) -> u64 {
        let mut previous = self.compaction_write_bytes_baseline.lock().unwrap();
        let current = self.db_options.get_ticker_count(Ticker::CompactWriteBytes);
        let delta = current.wrapping_sub(*previous);
        *previous = current;
        delta
    }

    /// `rocksdb.stall.micros` since the previous sample. The first sample covers stalls
    /// since open.
    pub fn take_stall_micros(&self) -> u64 {
        let mut previous = self.stall_micros_baseline.lock().unwrap();
        let current = self.db_options.get_ticker_count(Ticker::StallMicros);
        let delta = current.wrapping_sub(*previous);
        *previous = current;
        delta
    }

    pub fn set_stats_level(&self, level: StatsLevel) {
        self.db_options.set_statistics_level(level.to_crate());
    }

    pub fn get(&self, key: impl AsRef<[u8]>) -> Result<Option<DBPinnableSlice<'_>>> {
        match self.db.get_pinned(key) {
            Ok(v) => Ok(v),
            Err(e) => Err(Error::RocksDBError(format!("RocksDB fail: {e:?}"))),
        }
    }

    pub fn put(&self, key: impl AsRef<[u8]>, value: impl AsRef<[u8]>, sync: bool) -> Result<()> {
        match self
            .db
            .put_opt(key, value, &self.write_options[sync as usize])
        {
            Ok(v) => Ok(v),
            Err(e) => Err(Error::RocksDBError(format!("RocksDB fail: {e:?}"))),
        }
    }

    pub fn delete(&self, key: impl AsRef<[u8]>, sync: bool) -> Result<()> {
        match self.db.delete_opt(key, &self.write_options[sync as usize]) {
            Ok(v) => Ok(v),
            Err(e) => Err(Error::RocksDBError(format!("RocksDB fail: {e:?}"))),
        }
    }

    pub fn new_write_batch() -> WriteBatch {
        WriteBatch::default()
    }

    pub fn write(&self, batch: WriteBatch, sync: bool) -> Result<()> {
        match self.db.write_opt(batch, &self.write_options[sync as usize]) {
            Ok(v) => Ok(v),
            Err(e) => Err(Error::RocksDBError(format!("RocksDB fail: {e:?}"))),
        }
    }

    pub fn new_iterator(&self) -> RocksDBIterator<'_> {
        self.new_iterator_with_max_count(u64::MAX)
    }

    /// Use the expected scan limit as a readahead hint, not an iteration bound.
    /// Limits up to 4096 retain RocksDB's automatic readahead instead of eagerly
    /// reading 4 MiB from each SST. Larger and unlimited scans keep bulk readahead.
    /// Record sizes vary, so this is a scan-size heuristic, not a byte budget.
    pub fn new_iterator_with_max_count(&self, max_count: u64) -> RocksDBIterator<'_> {
        const SMALL_SCAN_MAX_COUNT: u64 = 4096;
        let mut read_options = ReadOptions::default();
        if max_count > SMALL_SCAN_MAX_COUNT {
            read_options.set_readahead_size(Size::mebibyte(4).into());
        }
        if self.use_direct_reads {
            read_options.fill_cache(false);
        }
        RocksDBIterator(self.db.raw_iterator_opt(read_options))
    }
}

impl Drop for RocksDB {
    fn drop(&mut self) {
        tracing::info!("RocksDB {:?} is closing...", self.db);
    }
}

pub struct RocksDBIterator<'a>(DBRawIterator<'a>);

impl RocksDBIterator<'_> {
    pub fn iterate<P, Fn>(&mut self, prefix: P, mut func: Fn) -> Result<usize>
    where
        P: AsRef<[u8]>,
        Fn: FnMut(&[u8], &[u8]) -> Result<()>,
    {
        let it = &mut self.0;
        it.seek(prefix.as_ref());
        let mut count = 0;
        while it.valid() && it.key().unwrap().starts_with(prefix.as_ref()) {
            func(it.key().unwrap(), it.value().unwrap_or(&[]))?;
            it.next();
            count += 1;
        }
        self.status()?;
        Ok(count)
    }

    pub fn seek<P>(&mut self, prefix: P) -> Result<()>
    where
        P: AsRef<[u8]>,
    {
        self.0.seek(prefix.as_ref());
        self.status()
    }

    pub fn valid(&self) -> bool {
        self.0.valid()
    }

    pub fn status(&self) -> Result<()> {
        self.0
            .status()
            .map_err(|e| Error::RocksDBError(e.to_string()))
    }

    pub fn next(&mut self) {
        self.0.next();
    }

    pub fn key(&self) -> Option<&[u8]> {
        self.0.key()
    }

    pub fn value(&self) -> Option<&[u8]> {
        self.0.value()
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn test_rocksdb_create_get_set() {
        use super::super::*;
        let dir = tempfile::tempdir().unwrap();

        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();

        let value = rocksdb.get("merry".as_bytes()).unwrap();
        assert!(value.is_none());

        rocksdb
            .put("merry".as_bytes(), "world".as_bytes(), false)
            .unwrap();

        let value = rocksdb.get("merry".as_bytes()).unwrap();
        assert_eq!(value.as_deref(), Some("world".as_bytes()));

        let mut batch = RocksDB::new_write_batch();
        batch.put("merry", "RocksDB");
        batch.put("peace", "love");
        rocksdb.write(batch, false).unwrap();

        let value = rocksdb.get("merry".as_bytes()).unwrap();
        assert_eq!(value.as_deref(), Some("RocksDB".as_bytes()));
        let value = rocksdb.get("peace".as_bytes()).unwrap();
        assert_eq!(value.as_deref(), Some("love".as_bytes()));

        let mut batch = RocksDB::new_write_batch();
        batch.merge("merry", "1");
        batch.merge("merry", "2");
        for i in 0..16 {
            batch.merge("merge", format!("{i}"));
        }
        rocksdb.write(batch, false).unwrap();

        let value = rocksdb.get("merry".as_bytes()).unwrap();
        assert_eq!(value.as_deref(), Some("RocksDB12".as_bytes()));
        let value = rocksdb.get("merge".as_bytes()).unwrap();
        assert_eq!(value.as_deref(), Some("0123456789101112131415".as_bytes()));

        let mut it = rocksdb.new_iterator();
        let mut count = 0;
        let mut runner = |_: &[u8], _: &[u8]| {
            count += 1;
            crate::Result::Ok(())
        };

        assert_eq!(it.iterate("m", &mut runner).unwrap(), 2);
        assert_eq!(it.iterate("a", &mut runner).unwrap(), 0);
        assert_eq!(it.iterate("z", &mut runner).unwrap(), 0);

        let config = RocksDBConfig {
            path: std::path::Path::new("/proc/test").into(),
            create: true,
            ..Default::default()
        };
        assert!(RocksDB::open::<MetaMergeOp>(&config).is_err());
    }

    #[test]
    fn test_rocksdb_corrupt_wal() {
        use super::super::*;

        // Reopen a DB with 16 records in the WAL after `change`, and count the records.
        let reopen = |change: fn(&mut Vec<u8>)| {
            let dir = tempfile::tempdir().unwrap();
            let config = RocksDBConfig {
                path: dir.path().into(),
                create: true,
                ..Default::default()
            };
            let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();
            for i in 0..16u8 {
                rocksdb.put([i], [i; 64], true).unwrap();
            }
            drop(rocksdb);

            let mut wals = std::fs::read_dir(dir.path())
                .unwrap()
                .map(|entry| entry.unwrap().path())
                .filter(|path| path.extension().is_some_and(|ext| ext == "log"));
            let wal = wals.next().unwrap();
            assert!(wals.next().is_none());
            let mut data = std::fs::read(&wal).unwrap();
            change(&mut data);
            std::fs::write(&wal, data).unwrap();

            RocksDB::open::<MetaMergeOp>(&config)
                .map(|db| (0..16u8).filter(|i| db.get([*i]).unwrap().is_some()).count())
        };

        assert_eq!(reopen(|_| ()).unwrap(), 16);
        // The last write was interrupted.
        assert_eq!(reopen(|wal| wal.truncate(wal.len() - 10)).unwrap(), 15);
        // A complete record is corrupt.
        assert!(reopen(|wal| wal[50] ^= 1).is_err());
        assert!(reopen(|wal| *wal.last_mut().unwrap() ^= 1).is_err());
    }

    #[test]
    fn test_rocksdb_metrics_since_last_sample() {
        use super::super::*;

        let dir = tempfile::tempdir().unwrap();
        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            // RocksDB still creates its default block cache; zero only keeps the wrapper from
            // enabling `cache_index_and_filter_blocks`, so filter and index blocks stay out of
            // the hit and miss tickers.
            block_cache_size: 0,
            stats_level: StatsLevel::ExceptDetailedTimers,
            ..Default::default()
        };
        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();
        let mut batch = RocksDB::new_write_batch();
        batch.put("key", vec![0x5a; 4096]);
        rocksdb.write(batch, true).unwrap();

        assert!(rocksdb.take_db_write_bytes() > 0);
        assert!(rocksdb.take_db_write_count_micros().count > 0);
        assert!(rocksdb.take_wal_sync_count_micros().count > 0);

        assert_eq!(rocksdb.take_db_write_bytes(), 0);
        assert_eq!(
            rocksdb.take_db_write_count_micros(),
            crate::RocksDBHistogramCountMicros::default()
        );
        assert_eq!(
            rocksdb.take_wal_sync_count_micros(),
            crate::RocksDBHistogramCountMicros::default()
        );

        rocksdb.db.flush().unwrap();
        // The first lookup fills the cold block cache; the repeats hit it.
        for _ in 0..3 {
            assert!(rocksdb.get(b"key").unwrap().is_some());
        }
        let mut iter = rocksdb.new_iterator();
        iter.seek(b"key").unwrap();
        assert!(iter.valid());

        assert_eq!(rocksdb.take_db_get_count_micros().count, 3);
        assert_eq!(rocksdb.take_db_seek_count_micros().count, 1);
        // The first get loads the single data block and misses; the two later gets and the
        // seek each hit it.
        assert_eq!(rocksdb.take_block_cache_miss_count(), 1);
        assert_eq!(rocksdb.take_block_cache_hit_count(), 3);

        // `Next` advances the iterator without a new keyed seek.
        iter.next();
        assert_eq!(rocksdb.take_db_seek_count_micros().count, 0);

        // Sampling drains the deltas.
        assert_eq!(
            rocksdb.take_db_get_count_micros(),
            crate::RocksDBHistogramCountMicros::default()
        );
        assert_eq!(
            rocksdb.take_db_seek_count_micros(),
            crate::RocksDBHistogramCountMicros::default()
        );
        assert_eq!(rocksdb.take_block_cache_hit_count(), 0);
        assert_eq!(rocksdb.take_block_cache_miss_count(), 0);
    }

    #[test]
    fn test_set_stats_level_applies_to_open_db() {
        use super::super::*;

        let dir = tempfile::tempdir().unwrap();
        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            stats_level: StatsLevel::DisableAll,
            ..Default::default()
        };
        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();
        let write = || {
            let mut batch = RocksDB::new_write_batch();
            batch.put("key", vec![0x5a; 4096]);
            rocksdb.write(batch, true).unwrap();
        };

        write();
        assert_eq!(
            rocksdb.take_db_write_count_micros(),
            crate::RocksDBHistogramCountMicros::default()
        );
        assert_eq!(rocksdb.take_db_write_bytes(), 0);

        rocksdb.set_stats_level(StatsLevel::ExceptDetailedTimers);
        write();
        assert!(rocksdb.take_db_write_count_micros().count > 0);
        assert!(rocksdb.take_db_write_bytes() > 0);

        rocksdb.set_stats_level(StatsLevel::DisableAll);
        write();
        assert_eq!(
            rocksdb.take_db_write_count_micros(),
            crate::RocksDBHistogramCountMicros::default()
        );
        assert_eq!(rocksdb.take_db_write_bytes(), 0);
    }

    #[test]
    fn test_level0_and_immutable_memtable_counts() {
        use super::super::*;

        let dir = tempfile::tempdir().unwrap();
        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();
        rocksdb
            .db
            .set_options(&[("disable_auto_compactions", "true")])
            .unwrap();

        assert_eq!(rocksdb.level0_file_count(), 0);
        assert_eq!(rocksdb.immutable_memtable_count(), 0);

        // Each flush publishes one level-0 file; with auto compaction off they accumulate.
        for files in 1..=2 {
            let mut batch = RocksDB::new_write_batch();
            batch.put("key", vec![0x5a; 4096]);
            rocksdb.write(batch, false).unwrap();
            rocksdb.db.flush().unwrap();
            assert_eq!(rocksdb.level0_file_count(), files);
            assert_eq!(rocksdb.immutable_memtable_count(), 0);
        }
    }

    #[test]
    fn test_write_bytes_since_last_sample() {
        use super::super::*;
        use sfzhou_rocksdb::{statistics::Ticker, BottommostLevelCompaction, CompactOptions};
        use std::sync::Barrier;

        let dir = tempfile::tempdir().unwrap();
        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };
        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();
        rocksdb
            .db
            .set_options(&[("disable_auto_compactions", "true")])
            .unwrap();
        let totals = || {
            (
                rocksdb
                    .db_options
                    .get_ticker_count(Ticker::CompactWriteBytes),
                rocksdb.db_options.get_ticker_count(Ticker::FlushWriteBytes),
            )
        };
        let write = |version| {
            let mut batch = RocksDB::new_write_batch();
            for index in 0..128 {
                batch.put(format!("key_{index:06}"), vec![version; 4096]);
            }
            rocksdb.write(batch, true).unwrap();
        };
        let mut options = CompactOptions::default();
        options.set_bottommost_level_compaction(BottommostLevelCompaction::Force);
        let compact = || {
            rocksdb
                .db
                .compact_range_opt(None::<&[u8]>, None::<&[u8]>, &options);
        };
        assert_eq!(totals(), (0, 0));

        // Overlapping SSTs require real compaction I/O, not just a trivial move.
        for version in 0..2 {
            let before = totals();
            write(version);
            assert_eq!(totals(), before, "WAL writes must not count");
            rocksdb.db.flush().unwrap();
            assert_eq!(totals().0, 0);
            assert!(totals().1 > before.1);
        }
        let before_compaction = totals();
        compact();
        let first = totals();
        assert!(first.0 > 0);
        assert_eq!(first.1, before_compaction.1);

        // Sampling compaction repeatedly must leave all pending flush bytes intact.
        // Each first sample includes all writes since open, then consumes them.
        assert_eq!(rocksdb.take_compaction_write_bytes(), first.0);
        assert_eq!(rocksdb.take_compaction_write_bytes(), 0);
        assert_eq!(rocksdb.take_flush_write_bytes(), first.1);
        assert_eq!(rocksdb.take_flush_write_bytes(), 0);

        write(2);
        rocksdb.db.flush().unwrap();
        let after_flush = totals();
        assert_eq!(rocksdb.take_compaction_write_bytes(), 0);
        let flush = rocksdb.take_flush_write_bytes();
        assert!(flush > 0);
        assert_eq!(flush, after_flush.1 - first.1);
        assert_eq!(rocksdb.take_flush_write_bytes(), 0);

        compact();
        let after_compaction = totals();
        assert_eq!(rocksdb.take_flush_write_bytes(), 0);
        let compaction = rocksdb.take_compaction_write_bytes();
        assert!(compaction > 0);
        assert_eq!(compaction, after_compaction.0 - after_flush.0);
        assert_eq!(rocksdb.take_compaction_write_bytes(), 0);

        // Reverse the order: frequent flush samples must preserve pending compaction.
        write(3);
        rocksdb.db.flush().unwrap();
        compact();
        let reversed = totals();
        assert!(reversed.0 > after_compaction.0);
        assert!(reversed.1 > after_compaction.1);
        assert_eq!(
            rocksdb.take_flush_write_bytes(),
            reversed.1 - after_compaction.1
        );
        assert_eq!(rocksdb.take_flush_write_bytes(), 0);
        assert_eq!(
            rocksdb.take_compaction_write_bytes(),
            reversed.0 - after_compaction.0
        );
        assert_eq!(rocksdb.take_compaction_write_bytes(), 0);

        // Concurrent collectors share each baseline, including across later rounds.
        for version in 4..6 {
            let before = totals();
            write(version);
            rocksdb.db.flush().unwrap();
            compact();
            let after = totals();
            let pending = (after.0 - before.0, after.1 - before.1);
            assert!(pending.0 > 0);
            assert!(pending.1 > 0);
            let barrier = Barrier::new(8);
            let sampled = std::thread::scope(|scope| {
                let handles: Vec<_> = (0..8)
                    .map(|_| {
                        scope.spawn(|| {
                            barrier.wait();
                            (
                                rocksdb.take_compaction_write_bytes(),
                                rocksdb.take_flush_write_bytes(),
                            )
                        })
                    })
                    .collect();
                handles.into_iter().fold((0, 0), |total, handle| {
                    let sample = handle.join().unwrap();
                    (total.0 + sample.0, total.1 + sample.1)
                })
            });
            assert_eq!(sampled, pending);
            assert_eq!(rocksdb.take_compaction_write_bytes(), 0);
            assert_eq!(rocksdb.take_flush_write_bytes(), 0);
        }
        drop(rocksdb);

        // Statistics belong to an open DB instance and are not persisted.
        let reopened = RocksDB::open::<MetaMergeOp>(&RocksDBConfig {
            create: false,
            ..config
        })
        .unwrap();
        assert_eq!(reopened.take_compaction_write_bytes(), 0);
        assert_eq!(reopened.take_flush_write_bytes(), 0);
    }

    #[test]
    fn test_rocksdb_parallel_write() {
        use super::super::*;
        use std::sync::Arc;
        let dir = tempfile::tempdir().unwrap();

        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        let rocksdb = Arc::new(RocksDB::open::<MetaMergeOp>(&config).unwrap());

        const T: usize = 16;
        const N: usize = 1000;
        let mut threads = vec![];
        for i in 0..T {
            let rocksdb = rocksdb.clone();
            threads.push(
                std::thread::Builder::new()
                    .name(format!("test-{i}"))
                    .spawn(move || {
                        for j in 0..N {
                            let value = [j as u8; 32];
                            let mut batch = RocksDB::new_write_batch();
                            batch.put(format!("a{}atesta", i * N + j), value);
                            batch.put(format!("b{}btestb", i * N + j), value);
                            batch.merge(format!("m{}mtestm", i * N + j), value);
                            rocksdb.write(batch, false).unwrap();
                        }
                    })
                    .unwrap(),
            )
        }

        for thread in threads {
            thread.join().unwrap();
        }
    }

    #[test]
    fn test_rocksdb_invalid_merge() {
        use super::super::*;
        let dir = tempfile::tempdir().unwrap();

        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            ..Default::default()
        };

        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();

        let mut batch = RocksDB::new_write_batch();
        batch.merge("invalid_merge", "");
        rocksdb.write(batch, false).unwrap();

        assert!(rocksdb.get("invalid_merge").is_err());

        let mut runner = |_: &[u8], _: &[u8]| crate::Result::Ok(());
        let mut it = rocksdb.new_iterator();
        assert!(it.iterate("invalid_merge", &mut runner).is_err());

        assert!(it.seek("invalid_merge").is_err());

        assert!(rocksdb.put("invalid_merge", "ok", false).is_ok());
        assert!(rocksdb.get("invalid_merge").is_ok());
        drop(it);

        let mut it = rocksdb.new_iterator();
        assert_eq!(it.iterate("invalid_merge", &mut runner), Ok(1));

        it.seek("invalid_merge").unwrap();
        assert!(it.valid());
        assert_eq!(it.key().unwrap(), "invalid_merge".as_bytes());
        assert_eq!(it.value().unwrap(), "ok".as_bytes());

        it.next();
        assert!(!it.valid());
        assert!(it.status().is_ok());

        drop(it);
        drop(rocksdb);
        let config = RocksDBConfig {
            path: dir.path().into(),
            create: false,
            read_only: true,
            ..Default::default()
        };
        RocksDB::open::<MetaMergeOp>(&config).unwrap();
    }

    #[test]
    fn test_small_iterator_avoids_large_sst_readahead() {
        use super::*;
        use sfzhou_rocksdb::{statistics::Ticker, DBCompressionType};

        let dir = tempfile::tempdir().unwrap();
        let mut options = Options::default();
        options.create_if_missing(true);
        options.set_use_direct_reads(true);
        options.set_compression_type(DBCompressionType::None);
        options.set_disable_auto_compactions(true);
        options.enable_statistics();

        // An uncompressed SST larger than the full-scan readahead prevents
        // compression or reaching EOF from hiding the extra physical reads.
        let db = DB::open(&options, dir.path()).unwrap();
        let mut batch = WriteBatch::default();
        let value = vec![42; 2048];
        for index in 0..4096 {
            batch.put(format!("key_{index:06}"), &value);
        }
        db.write(batch).unwrap();
        db.flush().unwrap();
        drop(db);

        let rocksdb = RocksDB {
            db: DB::open(&options, dir.path()).unwrap(),
            db_options: options.clone(),
            db_get_baseline: std::sync::Mutex::new(RocksDBHistogramCountMicros::default()),
            db_seek_baseline: std::sync::Mutex::new(RocksDBHistogramCountMicros::default()),
            block_cache_hit_baseline: std::sync::Mutex::new(0),
            block_cache_miss_baseline: std::sync::Mutex::new(0),
            db_write_bytes_baseline: std::sync::Mutex::new(0),
            db_write_baseline: std::sync::Mutex::new(RocksDBHistogramCountMicros::default()),
            wal_sync_baseline: std::sync::Mutex::new(RocksDBHistogramCountMicros::default()),
            flush_write_bytes_baseline: std::sync::Mutex::new(0),
            compaction_write_bytes_baseline: std::sync::Mutex::new(0),
            stall_micros_baseline: std::sync::Mutex::new(0),
            write_options: [WriteOptions::default(), WriteOptions::default()],
            use_direct_reads: true,
        };
        // These file-reader counters include prefetch bytes, unlike
        // PerfMetric::BlockReadByte, which counts requested blocks only.
        let read_bytes = || {
            options.get_ticker_count(Ticker::LastLevelReadBytes)
                + options.get_ticker_count(Ticker::NonLastLevelReadBytes)
        };
        let scan = |max_count| {
            let before = read_bytes();
            let mut it = rocksdb.new_iterator_with_max_count(max_count);
            it.seek(b"key_000000").unwrap();
            for index in 0..8 {
                assert_eq!(it.key().unwrap(), format!("key_{index:06}").as_bytes());
                assert_eq!(it.value().unwrap(), value.as_slice());
                it.next();
            }
            it.status().unwrap();
            drop(it);
            read_bytes() - before
        };

        // Both iterators read the same records, and direct-read scans do not
        // populate the data block cache, keeping both measurements comparable.
        let bounded_bytes = scan(8);
        let unlimited_bytes = scan(u64::MAX);
        assert!(bounded_bytes > 0, "the bounded scan must read the SST");
        assert!(
            unlimited_bytes > bounded_bytes * 16,
            "bounded scan read {bounded_bytes} bytes; unlimited scan read {unlimited_bytes} bytes"
        );
    }

    #[test]
    fn test_rocksdb_direct_reads_with_block_cache() {
        use super::super::*;
        let dir = tempfile::tempdir().unwrap();

        let config = RocksDBConfig {
            path: dir.path().into(),
            create: true,
            use_direct_reads: true,
            block_cache_size: 64 * 1024 * 1024, // 64 MiB
            ..Default::default()
        };

        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();
        assert!(rocksdb.use_direct_reads);

        // Write enough data to span multiple SST blocks.
        const N: usize = 1000;
        for i in 0..N {
            let key = format!("key_{:06}", i);
            let value = vec![i as u8; 512];
            rocksdb.put(key.as_bytes(), &value, false).unwrap();
        }

        // Flush memtable to SST so that reads go through direct I/O path.
        rocksdb.db.flush().unwrap();

        // Point reads should work correctly.
        for i in 0..N {
            let key = format!("key_{:06}", i);
            let value = rocksdb.get(key.as_bytes()).unwrap().unwrap();
            assert_eq!(value.len(), 512);
            assert_eq!(value[0], i as u8);
        }

        // Iterator scan should work correctly (fill_cache=false when direct reads).
        let mut it = rocksdb.new_iterator();
        let mut count = 0;
        let mut runner = |key: &[u8], value: &[u8]| {
            assert!(key.starts_with(b"key_"));
            assert_eq!(value.len(), 512);
            count += 1;
            crate::Result::Ok(())
        };
        assert_eq!(it.iterate("key_", &mut runner).unwrap(), N);

        // Reopen with direct reads disabled — iterator should still work.
        drop(it);
        drop(rocksdb);
        let config = RocksDBConfig {
            path: dir.path().into(),
            create: false,
            use_direct_reads: false,
            block_cache_size: 64 * 1024 * 1024,
            ..Default::default()
        };
        let rocksdb = RocksDB::open::<MetaMergeOp>(&config).unwrap();
        assert!(!rocksdb.use_direct_reads);

        let value = rocksdb.get("key_000000".as_bytes()).unwrap().unwrap();
        assert_eq!(value[0], 0u8);

        let mut it = rocksdb.new_iterator();
        let mut runner = |_: &[u8], _: &[u8]| crate::Result::Ok(());
        assert_eq!(it.iterate("key_", &mut runner).unwrap(), N);
    }
}
