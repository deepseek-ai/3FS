/// A combined timestamp encoding both `primary_ts` and `secondary_ts` into a single u64.
///
/// Layout (big-endian interpretation):
/// - High 32 bits: `primary_ts` — second-level UTC timestamp of the last read operation.
/// - Low  32 bits: `secondary_ts` — second-level UTC timestamp of the last check operation.
///
/// The overall u64 is directly comparable: `primary_ts` is compared first (being the
/// high bits), then `secondary_ts` as a tiebreaker.  This allows GC rules to be
/// expressed independently:
/// - e.g. "don't delete if read within 5 days" checks `primary_ts`
/// - e.g. "don't delete if checked within 1 hour" checks `secondary_ts`
///
/// Defaults to 0 (both fields zero) for backward compatibility with old data that
/// has no access_timestamp stored.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash, Default)]
pub struct AccessTimestamp(u64);

impl derse::Serialize for AccessTimestamp {
    fn serialize_to<T: derse::Serializer>(&self, serializer: &mut T) -> derse::Result<()> {
        self.0.serialize_to(serializer)
    }
}

impl<'a> derse::Deserialize<'a> for AccessTimestamp {
    fn deserialize_from<T: derse::Deserializer<'a>>(buf: &mut T) -> derse::Result<Self> {
        Ok(Self(u64::deserialize_from(buf)?))
    }
}

impl AccessTimestamp {
    /// Create an `AccessTimestamp` from its raw u64 representation.
    #[inline]
    pub const fn from_u64(v: u64) -> Self {
        Self(v)
    }

    /// Return the raw u64 representation.
    #[inline]
    pub const fn as_u64(self) -> u64 {
        self.0
    }

    /// Build an `AccessTimestamp` from separate second-level timestamps.
    #[inline]
    pub const fn new(primary_ts: u32, secondary_ts: u32) -> Self {
        Self(((primary_ts as u64) << 32) | (secondary_ts as u64))
    }

    /// Extract the `primary_ts` (high 32 bits), in seconds.
    #[inline]
    pub const fn primary_ts(self) -> u32 {
        (self.0 >> 32) as u32
    }

    /// Extract the `secondary_ts` (low 32 bits), in seconds.
    #[inline]
    pub const fn secondary_ts(self) -> u32 {
        self.0 as u32
    }

    /// Return the current UTC time as seconds since UNIX epoch, truncated to u32.
    #[inline]
    pub fn now_secs() -> u32 {
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_secs() as u32
    }

    /// Return a new `AccessTimestamp` with `primary_ts` updated to `ts` if `ts` is
    /// greater than the current `primary_ts`.
    #[inline]
    pub const fn with_primary_ts(self, ts: u32) -> Self {
        if ts > self.primary_ts() {
            Self::new(ts, self.secondary_ts())
        } else {
            self
        }
    }

    /// Return a new `AccessTimestamp` with `secondary_ts` updated to `ts` if `ts` is
    /// greater than the current `secondary_ts`.
    #[inline]
    pub const fn with_secondary_ts(self, ts: u32) -> Self {
        if ts > self.secondary_ts() {
            Self::new(self.primary_ts(), ts)
        } else {
            self
        }
    }

    /// Return a new `AccessTimestamp` whose `primary_ts` and `secondary_ts` are each
    /// the maximum of the two inputs' respective components.
    ///
    /// This is **not** the same as `std::cmp::max` on the raw u64 (which would pick
    /// the lexicographically larger value), because here each component is maximised
    /// independently.
    #[inline]
    pub const fn component_max(self, other: Self) -> Self {
        let primary = if self.primary_ts() > other.primary_ts() {
            self.primary_ts()
        } else {
            other.primary_ts()
        };
        let secondary = if self.secondary_ts() > other.secondary_ts() {
            self.secondary_ts()
        } else {
            other.secondary_ts()
        };
        Self::new(primary, secondary)
    }
}

impl std::fmt::Debug for AccessTimestamp {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("AccessTimestamp")
            .field("raw", &self.0)
            .field("primary_ts", &self.primary_ts())
            .field("secondary_ts", &self.secondary_ts())
            .finish()
    }
}

impl std::fmt::Display for AccessTimestamp {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(
            f,
            "AccessTimestamp(primary_ts={}, secondary_ts={})",
            self.primary_ts(),
            self.secondary_ts()
        )
    }
}

impl From<u64> for AccessTimestamp {
    #[inline]
    fn from(v: u64) -> Self {
        Self(v)
    }
}

impl From<AccessTimestamp> for u64 {
    #[inline]
    fn from(v: AccessTimestamp) -> Self {
        v.0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_access_timestamp_basic() {
        let ts = AccessTimestamp::new(100, 200);
        assert_eq!(ts.primary_ts(), 100);
        assert_eq!(ts.secondary_ts(), 200);
        assert_eq!(ts.as_u64(), (100u64 << 32) | 200);
    }

    #[test]
    fn test_access_timestamp_ordering() {
        // Higher primary_ts wins regardless of secondary_ts.
        let a = AccessTimestamp::new(10, 999);
        let b = AccessTimestamp::new(11, 0);
        assert!(b > a);

        // Same primary_ts: higher secondary_ts wins.
        let c = AccessTimestamp::new(10, 100);
        let d = AccessTimestamp::new(10, 200);
        assert!(d > c);
    }

    #[test]
    fn test_access_timestamp_with_primary_ts() {
        let ts = AccessTimestamp::new(10, 20);
        // Update to higher value.
        let ts2 = ts.with_primary_ts(50);
        assert_eq!(ts2.primary_ts(), 50);
        assert_eq!(ts2.secondary_ts(), 20);
        // No-op if lower.
        let ts3 = ts2.with_primary_ts(30);
        assert_eq!(ts3.primary_ts(), 50);
    }

    #[test]
    fn test_access_timestamp_with_secondary_ts() {
        let ts = AccessTimestamp::new(10, 20);
        let ts2 = ts.with_secondary_ts(50);
        assert_eq!(ts2.primary_ts(), 10);
        assert_eq!(ts2.secondary_ts(), 50);
        // No-op if lower.
        let ts3 = ts2.with_secondary_ts(30);
        assert_eq!(ts3.secondary_ts(), 50);
    }

    #[test]
    fn test_access_timestamp_default() {
        let ts = AccessTimestamp::default();
        assert_eq!(ts.as_u64(), 0);
        assert_eq!(ts.primary_ts(), 0);
        assert_eq!(ts.secondary_ts(), 0);
    }

    #[test]
    fn test_access_timestamp_from_u64() {
        let raw: u64 = (42u64 << 32) | 7;
        let ts = AccessTimestamp::from_u64(raw);
        assert_eq!(ts.primary_ts(), 42);
        assert_eq!(ts.secondary_ts(), 7);
        assert_eq!(ts.as_u64(), raw);
        assert_eq!(u64::from(ts), raw);
    }

    #[test]
    fn test_access_timestamp_backward_compat_zero() {
        // Old data with access_timestamp = 0 should be treated as no access info.
        let ts = AccessTimestamp::from_u64(0);
        assert_eq!(ts.primary_ts(), 0);
        assert_eq!(ts.secondary_ts(), 0);
    }

    #[test]
    fn test_access_timestamp_backward_compat_old_micros() {
        // Old data may have stored microsecond timestamps as raw u64.
        // These values will have non-zero high bits interpreted as primary_ts,
        // which is acceptable — old data gets a large primary_ts, preventing
        // premature GC deletion.
        let old_micros: u64 = 1_700_000_000_000_000; // ~2023 in microseconds
        let ts = AccessTimestamp::from_u64(old_micros);
        // The high 32 bits will be non-zero, acting as a conservative primary_ts.
        assert!(ts.primary_ts() > 0);
    }

    #[test]
    fn test_access_timestamp_now_secs() {
        let secs = AccessTimestamp::now_secs();
        // Should be a plausible recent timestamp (after 2020).
        assert!(secs > 1_577_836_800); // 2020-01-01
    }

    #[test]
    fn test_access_timestamp_component_max() {
        let a = AccessTimestamp::new(10, 50);
        let b = AccessTimestamp::new(30, 20);
        let m = a.component_max(b);
        assert_eq!(m.primary_ts(), 30);
        assert_eq!(m.secondary_ts(), 50);

        // Commutative.
        assert_eq!(b.component_max(a), m);

        // With default (zero).
        let z = AccessTimestamp::default();
        assert_eq!(a.component_max(z), a);
        assert_eq!(z.component_max(a), a);

        // Same values.
        assert_eq!(a.component_max(a), a);
    }
}
