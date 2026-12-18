//! Fixed-memory percentile estimates for nonnegative integer samples.
//!
//! Samples below 256 are exact. Larger values share one of 128 buckets per
//! power-of-two range, with a relative error below 0.8%. The maximum is exact.

pub(super) const BUCKET_COUNT: usize = 7_424;

pub(super) struct Histogram {
    buckets: Vec<u64>,
    pub(super) count: u64,
    pub(super) max: u64,
}

impl Default for Histogram {
    fn default() -> Self {
        Self {
            buckets: vec![0; BUCKET_COUNT],
            count: 0,
            max: 0,
        }
    }
}

impl Histogram {
    pub(super) fn bucket(value: u64) -> usize {
        if value < 256 {
            value as usize
        } else {
            let shift = 56 - value.leading_zeros();
            128 * shift as usize + (value >> shift) as usize
        }
    }

    pub(super) fn bucket_upper(index: usize) -> u64 {
        if index < 256 {
            index as u64
        } else {
            let shift = index / 128 - 1;
            let lower = (128 + (index % 128) as u64) << shift;
            lower | ((1_u64 << shift) - 1)
        }
    }

    pub(super) fn record(&mut self, value: u64) {
        let bucket = &mut self.buckets[Self::bucket(value)];
        *bucket = bucket.saturating_add(1);
        self.count = self.count.saturating_add(1);
        self.max = self.max.max(value);
    }

    pub(super) fn merge(&mut self, other: &Self) {
        for (ours, theirs) in self.buckets.iter_mut().zip(&other.buckets) {
            *ours = ours.saturating_add(*theirs);
        }
        self.count = self.count.saturating_add(other.count);
        self.max = self.max.max(other.max);
    }

    /// Return the upper bound of the nearest-rank percentile (1–100).
    pub(super) fn percentile(&self, percent: u64) -> Option<u64> {
        if self.count == 0 {
            return None;
        }
        // u128 keeps the rank calculation safe even for u64-sized counts.
        let rank = (u128::from(self.count) * u128::from(percent)).div_ceil(100);
        let mut seen = 0_u128;
        for (index, count) in self.buckets.iter().enumerate() {
            seen += u128::from(*count);
            if seen >= rank {
                return Some(Self::bucket_upper(index).min(self.max));
            }
        }
        unreachable!("histogram count must equal the sum of its buckets")
    }
}
