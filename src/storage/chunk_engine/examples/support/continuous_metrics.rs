//! Per-reporting-interval latency distributions, in microseconds.
//!
//! Histograms store exact integer values below 256 us, then 128 buckets per
//! power-of-two range. Quantiles report the bucket's upper bound (less than
//! 0.8% relative error); the maximum is exact. Memory is bounded regardless of
//! the number of samples, and recording needs no allocation after construction.
//! Request stage samples are the accumulated latency within one request, not
//! estimates of individual operation latency. Stages can overlap.
//! Persistence stages are sampled once per batch API call, independently of
//! chunk count. A combined persist/commit call has only one database sample.
//! `batch.db` is the pure per-DB-write latency; one batch performs up to two
//! writes (persist then commit), reported as `persist.db`/`commit.db`.
//! `db/chunk` and `db/op` normalise `batch.db` by batch chunk count and
//! WriteBatch operation count; `batch.ops` reports that operation count so
//! operand coalescing can be verified directly.
//! GC threads report the same phases under the `gc.*` prefix.
//! Write latency is additionally split into checksum / update / update.out /
//! wait.batch / wait.pipe / submit / submit.out so the residual of `write`
//! (everything outside the measured stages) can be accounted for.
//! Output abbreviations: lock/lookup = metadata lock/lookup, alloc = allocation,
//! cow = copy-on-write, and prep/db/end = RocksDB prepare/write/finish.

use chunk_engine::{RocksDBMetrics, UpdateReq};

#[path = "histogram.rs"]
mod histogram;

use histogram::Histogram;

const STAGES: [&str; 25] = [
    "write",
    "lock",
    "lookup",
    "alloc",
    "pread",
    "pwrite",
    "cow",
    "cow.read",
    "persist.prep",
    "commit.prep",
    "batch.db",
    "commit.end",
    "persist.end",
    "db/chunk",
    "db/op",
    "checksum",
    "update",
    "update.out",
    "wait.batch",
    "wait.pipe",
    "submit",
    "submit.out",
    "persist.db",
    "commit.db",
    "batch.ops",
];

impl Histogram {
    fn summary(&self) -> Option<String> {
        (self.count > 0).then(|| {
            format!(
                "{}/{}/{}/{}",
                self.percentile(50).unwrap(),
                self.percentile(90).unwrap(),
                self.percentile(99).unwrap(),
                self.max
            )
        })
    }
}

pub struct WriteMetrics {
    histograms: [Histogram; STAGES.len()],
}

impl Default for WriteMetrics {
    fn default() -> Self {
        Self {
            histograms: std::array::from_fn(|_| Histogram::default()),
        }
    }
}

impl WriteMetrics {
    pub fn record_write(&mut self, total_us: u64, req: &UpdateReq) {
        self.histograms[0].record(total_us);
        for (histogram, (times, latency)) in self.histograms[1..8].iter_mut().zip([
            (req.meta_lock_times, req.meta_lock_latency),
            (req.meta_lookup_times, req.meta_lookup_latency),
            (req.allocate_times, req.allocate_latency),
            (req.pread_times, req.pread_latency),
            (req.pwrite_times, req.pwrite_latency),
            (req.copy_on_write_times, req.copy_on_write_latency),
            (req.copy_on_write_read_times, req.copy_on_write_read_latency),
        ]) {
            if times > 0 {
                histogram.record(latency);
            }
        }
    }

    /// `chunks` is the number of chunks written by this database call (both the
    /// persisted and the committed batch). It normalises the pure batch commit
    /// latency into a per-chunk cost that is independent of batching wait.
    pub fn record_batch(
        &mut self,
        db: &RocksDBMetrics,
        persisting: bool,
        committing: bool,
        chunks: u64,
    ) {
        for (histogram, (completed, value)) in self.histograms[8..13].iter_mut().zip([
            (persisting, db.persist_prepare_latency),
            (committing, db.commit_prepare_latency),
            (persisting || committing, db.update_latency),
            (committing, db.commit_finish_latency),
            (persisting, db.persist_finish_latency),
        ]) {
            if completed {
                histogram.record(value);
            }
        }
        if persisting || committing {
            if chunks > 0 {
                self.histograms[13].record(db.update_latency / chunks);
            }
            if db.write_batch_len > 0 {
                self.histograms[14].record(db.update_latency / db.write_batch_len);
            }
        }
        if persisting && !committing {
            self.histograms[22].record(db.update_latency);
        }
        if committing && !persisting {
            self.histograms[23].record(db.update_latency);
        }
        if persisting || committing {
            self.histograms[24].record(db.write_batch_len);
        }
    }

    /// Multi-stage split of one committed chunk's `write` latency:
    /// checksum, engine update total, update overhead outside staged latencies,
    /// batching wait, persist->commit pipeline gap, batch submit time and the
    /// submit time outside measured RocksDB phases. `submit.out` is recorded
    /// once per batch submission, not per chunk.
    pub fn record_phases(
        &mut self,
        checksum_us: u64,
        update_us: u64,
        update_out_us: u64,
        wait_batch_us: u64,
        wait_pipe_us: u64,
        submit_us: u64,
    ) {
        for (index, value) in [
            checksum_us,
            update_us,
            update_out_us,
            wait_batch_us,
            wait_pipe_us,
            submit_us,
        ]
        .into_iter()
        .enumerate()
        {
            self.histograms[15 + index].record(value);
        }
    }

    pub fn record_submit_out(&mut self, submit_out_us: u64) {
        self.histograms[21].record(submit_out_us);
    }

    pub fn merge(&mut self, other: &Self) {
        for (ours, theirs) in self.histograms.iter_mut().zip(&other.histograms) {
            ours.merge(theirs);
        }
    }

    pub fn count(&self) -> u64 {
        self.histograms[0].count
    }

    pub fn columns(&self) -> Vec<(&'static str, Option<String>)> {
        STAGES
            .iter()
            .zip(&self.histograms)
            .map(|(&name, histogram)| (name, histogram.summary()))
            .collect()
    }
}

const GC_STAGES: [&str; 8] = [
    "gc.persist.prep",
    "gc.commit.prep",
    "gc.batch.db",
    "gc.db/chunk",
    "gc.db/op",
    "gc.persist.db",
    "gc.commit.db",
    "gc.batch.ops",
];

/// Batch-commit metrics for GC (delete) threads, kept separate from writer
/// metrics so write and delete batch costs can be compared independently.
pub struct GcMetrics {
    histograms: [Histogram; GC_STAGES.len()],
}

impl Default for GcMetrics {
    fn default() -> Self {
        Self {
            histograms: std::array::from_fn(|_| Histogram::default()),
        }
    }
}

impl GcMetrics {
    pub fn record_batch(
        &mut self,
        db: &RocksDBMetrics,
        persisting: bool,
        committing: bool,
        chunks: u64,
    ) {
        if persisting {
            self.histograms[0].record(db.persist_prepare_latency);
        }
        if committing {
            self.histograms[1].record(db.commit_prepare_latency);
        }
        if persisting || committing {
            self.histograms[2].record(db.update_latency);
            if chunks > 0 {
                self.histograms[3].record(db.update_latency / chunks);
            }
            if db.write_batch_len > 0 {
                self.histograms[4].record(db.update_latency / db.write_batch_len);
            }
        }
        if persisting && !committing {
            self.histograms[5].record(db.update_latency);
        }
        if committing && !persisting {
            self.histograms[6].record(db.update_latency);
        }
        if persisting || committing {
            self.histograms[7].record(db.write_batch_len);
        }
    }

    pub fn columns(&self) -> Vec<(&'static str, Option<String>)> {
        GC_STAGES
            .iter()
            .zip(&self.histograms)
            .map(|(&name, histogram)| (name, histogram.summary()))
            .collect()
    }
}

#[derive(Default)]
pub struct ReadMetrics {
    total: Histogram,
    pread: Histogram,
    misses: u64,
}

impl ReadMetrics {
    pub fn record(&mut self, total_us: u64, pread_us: u64) {
        self.total.record(total_us);
        self.pread.record(pread_us);
    }

    pub fn record_miss(&mut self) {
        self.misses = self.misses.saturating_add(1);
    }

    pub fn count(&self) -> u64 {
        self.total.count
    }

    pub fn misses(&self) -> u64 {
        self.misses
    }

    pub fn merge(&mut self, other: &Self) {
        self.total.merge(&other.total);
        self.pread.merge(&other.pread);
        self.misses = self.misses.saturating_add(other.misses);
    }

    pub fn columns(&self) -> Vec<(&'static str, Option<String>)> {
        vec![
            ("read", self.total.summary()),
            ("read.io", self.pread.summary()),
        ]
    }
}

#[cfg(test)]
mod tests {
    use super::histogram::BUCKET_COUNT;
    use super::*;

    #[test]
    fn quantiles_follow_nearest_rank_and_bucket_precision() {
        let mut histogram = Histogram::default();
        for value in 1..=10_000 {
            histogram.record(value);
        }
        for percent in [50, 90, 99] {
            let exact = percent * 100;
            let estimated = histogram.percentile(percent).unwrap();
            assert!(estimated >= exact);
            assert!((estimated - exact) * 128 < exact);
        }
        assert_eq!(histogram.count, 10_000);
        assert_eq!(histogram.max, 10_000);

        // Cover every bucket boundary, including the final u64 bucket.
        for value in 0..=255 {
            assert_eq!(Histogram::bucket_upper(Histogram::bucket(value)), value);
        }
        for exponent in 8..=63 {
            for mantissa in 128_u64..256 {
                let value = mantissa << (exponent - 7);
                let upper = Histogram::bucket_upper(Histogram::bucket(value));
                assert!(upper >= value);
                assert!(u128::from(upper - value) * 128 < u128::from(value));
                assert_eq!(Histogram::bucket(upper), Histogram::bucket(value));
            }
        }
    }

    #[test]
    fn absent_stages_are_not_samples_but_completed_zero_latency_is() {
        let mut metrics = WriteMetrics::default();
        let req = UpdateReq {
            meta_lock_times: 1,
            meta_lock_latency: 0,
            pwrite_times: 3,
            pwrite_latency: 150,
            // Even a nonzero field is ignored when no operation completed.
            pread_latency: 99,
            ..Default::default()
        };
        metrics.record_write(0, &req);
        for index in [0, 1] {
            assert_eq!(metrics.histograms[index].count, 1);
            assert_eq!(metrics.histograms[index].percentile(99), Some(0));
        }
        for index in [
            2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21,
        ] {
            assert_eq!(metrics.histograms[index].count, 0);
            assert_eq!(metrics.histograms[index].percentile(50), None);
        }
        assert_eq!(metrics.histograms[5].count, 1);
        assert_eq!(metrics.histograms[5].percentile(50), Some(150));

        assert_eq!(metrics.count(), 1);
        let columns = metrics.columns();
        assert_eq!(columns.len(), STAGES.len());
        assert_eq!(columns[0], ("write", Some("0/0/0/0".into())));
        assert_eq!(columns[1], ("lock", Some("0/0/0/0".into())));
        assert_eq!(columns[4], ("pread", None));
        assert_eq!(columns[5], ("pwrite", Some("150/150/150/150".into())));
    }

    #[test]
    fn batch_samples_distinguish_first_mixed_and_final_calls() {
        let mut metrics = WriteMetrics::default();
        let db = RocksDBMetrics {
            persist_prepare_latency: 1,
            commit_prepare_latency: 2,
            update_latency: 3,
            commit_finish_latency: 4,
            persist_finish_latency: 5,
            ..Default::default()
        };
        // First call only persists; absent commit stages are not samples.
        metrics.record_batch(&db, true, false, 4);
        assert_eq!(
            metrics.histograms[8..15]
                .iter()
                .map(|h| h.count)
                .collect::<Vec<_>>(),
            [1, 0, 1, 0, 1, 1, 0]
        );
        // A mixed call contributes one shared database sample, not two.
        metrics.record_batch(&db, true, true, 4);
        assert_eq!(
            metrics.histograms[8..15]
                .iter()
                .map(|h| h.count)
                .collect::<Vec<_>>(),
            [2, 1, 2, 1, 2, 2, 0]
        );
        // Final call only commits; empty API calls contribute nothing.
        metrics.record_batch(&db, false, true, 4);
        metrics.record_batch(&db, false, false, 0);
        assert_eq!(
            metrics.histograms[8..15]
                .iter()
                .map(|h| h.count)
                .collect::<Vec<_>>(),
            [2, 2, 3, 2, 2, 3, 0]
        );
        assert_eq!(metrics.count(), 0);
        for (index, value) in [1, 2, 3, 4, 5].into_iter().enumerate() {
            assert_eq!(metrics.histograms[8 + index].percentile(50), Some(value));
        }
        // db/chunk normalises the shared batch latency: 3us / 4 chunks -> 0us.
        assert_eq!(metrics.histograms[13].percentile(50), Some(0));
        assert_eq!(metrics.histograms[14].count, 0);
        for _ in 0..7 {
            metrics.record_write(10, &UpdateReq::default());
        }
        assert_eq!(metrics.count(), 7);
        assert_eq!(metrics.histograms[10].count, 3);
        assert_eq!(metrics.columns()[10], ("batch.db", Some("3/3/3/3".into())));
    }

    #[test]
    fn completed_batch_stages_accept_zero_latency() {
        let mut metrics = WriteMetrics::default();
        let mut db = RocksDBMetrics::default();
        db.write_batch_len = 1;
        metrics.record_batch(&db, false, false, 0);
        assert!(metrics.histograms.iter().all(|h| h.count == 0));
        metrics.record_batch(&db, true, true, 4);
        for histogram in &metrics.histograms[8..15] {
            assert_eq!(histogram.count, 1);
            assert_eq!(histogram.percentile(99), Some(0));
        }
        assert_eq!(metrics.count(), 0);
    }

    #[test]
    fn intervals_merge_reset_and_preserve_extreme_values() {
        let mut writer = WriteMetrics::default();
        let req = UpdateReq::default();
        let mut db = RocksDBMetrics {
            persist_prepare_latency: 4,
            ..Default::default()
        };
        writer.record_write(0, &req);
        writer.record_batch(&db, true, true, 4);
        let first = std::mem::take(&mut writer);
        assert!(writer.histograms.iter().all(|h| h.count == 0));
        db.persist_prepare_latency = 8;
        writer.record_write(u64::MAX, &req);
        writer.record_batch(&db, true, true, 4);

        let mut merged = WriteMetrics::default();
        merged.merge(&first);
        merged.merge(&writer);
        assert_eq!(merged.histograms[0].count, 2);
        assert_eq!(merged.histograms[0].percentile(50), Some(0));
        assert_eq!(merged.histograms[0].percentile(99), Some(u64::MAX));
        assert_eq!(merged.histograms[0].max, u64::MAX);
        assert_eq!(merged.histograms[8].percentile(50), Some(4));
        assert_eq!(merged.histograms[8].percentile(90), Some(8));
        assert_eq!(Histogram::bucket(u64::MAX), BUCKET_COUNT - 1);
        assert_eq!(Histogram::bucket_upper(BUCKET_COUNT - 1), u64::MAX);
    }

    #[test]
    fn read_misses_do_not_sample_latencies_and_zero_latency_is_valid() {
        let mut metrics = ReadMetrics::default();
        metrics.record_miss();
        assert_eq!(metrics.count(), 0);
        assert_eq!(metrics.misses(), 1);
        assert_eq!(metrics.columns(), vec![("read", None), ("read.io", None)]);

        metrics.record(0, 0);
        assert_eq!(metrics.count(), 1);
        assert_eq!(metrics.misses(), 1);
        assert_eq!(
            metrics.columns(),
            vec![
                ("read", Some("0/0/0/0".into())),
                ("read.io", Some("0/0/0/0".into())),
            ]
        );
    }

    #[test]
    fn read_intervals_merge_and_reset_successes_and_misses() {
        let mut reader = ReadMetrics::default();
        reader.record(10, 4);
        reader.record_miss();
        let first = std::mem::take(&mut reader);
        assert_eq!(reader.count(), 0);
        assert_eq!(reader.misses(), 0);
        assert_eq!(reader.columns(), vec![("read", None), ("read.io", None)]);

        reader.record(20, 8);
        reader.record_miss();
        reader.record_miss();
        let mut merged = ReadMetrics::default();
        merged.merge(&first);
        merged.merge(&reader);
        assert_eq!(merged.count(), 2);
        assert_eq!(merged.misses(), 3);
        assert_eq!(
            merged.columns(),
            vec![
                ("read", Some("10/20/20/20".into())),
                ("read.io", Some("4/8/8/8".into())),
            ]
        );
    }
}
