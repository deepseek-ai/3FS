use std::cmp::Ordering;

use crate::{Bytes, ChunkMeta, MetaKey};

/// The metadata needed to compare chunks during resynchronization.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SyncChunkMeta {
    pub chain_ver: u32,
    pub chunk_ver: u32,
    pub checksum: u32,
    pub uncommitted: bool,
}

impl From<&ChunkMeta> for SyncChunkMeta {
    fn from(meta: &ChunkMeta) -> Self {
        Self {
            chain_ver: meta.chain_ver,
            chunk_ver: meta.chunk_ver,
            checksum: meta.checksum,
            uncommitted: meta.uncommitted,
        }
    }
}

/// Compare logical chunk IDs in committed-key scan order.
///
/// IDs exclude the engine's namespace prefix, so the first byte is the encoding
/// marker. IDs beginning with >= 0x80 precede legacy IDs and follow ordinary
/// ascending byte order. Legacy IDs retain their complemented-byte order.
/// An empty ID precedes both regions; a prefix always precedes its extensions.
/// All sync filtering, merging and pagination use this same committed-key order.
pub fn compare_sync_chunk_ids(left: &[u8], right: &[u8]) -> Ordering {
    MetaKey::encoded_chunk_id(left, 0).cmp(MetaKey::encoded_chunk_id(right, 0))
}

/// A logical scan position, independent of the replica and namespace prefix.
///
/// `Start` precedes every ID and `End` follows every ID. `ChunkId` holds the
/// original binary ID **without** the namespace prefix. An empty ID is a valid
/// position distinct from both sentinels. Boundaries use committed-key order;
/// see [`compare_sync_chunk_ids`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SyncChunkBoundary {
    Start,
    ChunkId(Bytes),
    End,
}

impl SyncChunkBoundary {
    pub(crate) fn cmp_chunk_id(&self, id: &[u8]) -> Ordering {
        match self {
            Self::Start => Ordering::Less,
            Self::ChunkId(boundary_id) => compare_sync_chunk_ids(boundary_id, id),
            Self::End => Ordering::Greater,
        }
    }
}

impl Ord for SyncChunkBoundary {
    fn cmp(&self, other: &Self) -> Ordering {
        use SyncChunkBoundary::*;
        match (self, other) {
            (Start, Start) | (End, End) => Ordering::Equal,
            (Start, _) | (_, End) => Ordering::Less,
            (End, _) | (_, Start) => Ordering::Greater,
            (ChunkId(left), ChunkId(right)) => compare_sync_chunk_ids(left, right),
        }
    }
}

impl PartialOrd for SyncChunkBoundary {
    fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
        Some(self.cmp(other))
    }
}

/// A complete view of `[begin, covered_end)` for one sync-page call.
///
/// IDs exclude the namespace prefix and entries follow [`compare_sync_chunk_ids`].
/// Writing entries override committed entries with the same ID, including
/// uncommitted deletions and retained aborted writes. The committed limit does
/// not bound writing entries, so `entries.len()` may exceed that limit.
///
/// Each call creates a new view. Pages and retries do not share a snapshot.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SyncChunkPage {
    pub entries: Vec<(Bytes, SyncChunkMeta)>,
    /// Exclusive coverage end and inclusive start for the next page.
    pub covered_end: SyncChunkBoundary,
    /// Whether `covered_end` equals the requested exclusive upper bound.
    pub reached_upper_bound: bool,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_sync_id_order_matches_committed_keys() {
        let mut ids: Vec<Vec<u8>> = vec![vec![]];
        for byte in [0x00, 0x01, 0x7f, 0x80, 0x81, 0xfe, 0xff] {
            ids.push(vec![byte]);
            for second in [0x00, 0x01, 0x7f, 0xfe, 0xff] {
                ids.push(vec![byte, second]);
                ids.push(vec![byte, second, 0x00]);
                ids.push(vec![byte, second, 0xff]);
            }
        }
        for left in &ids {
            for right in &ids {
                assert_eq!(
                    compare_sync_chunk_ids(left, right),
                    MetaKey::chunk_meta_key(left, 0)
                        .as_ref()
                        .cmp(MetaKey::chunk_meta_key(right, 0).as_ref()),
                    "left={left:?}, right={right:?}"
                );
            }
        }
        assert_eq!(compare_sync_chunk_ids(&[0xff], &[0]), Ordering::Less);
        assert_eq!(compare_sync_chunk_ids(&[0xff], &[0xff, 0]), Ordering::Less);
        assert_eq!(
            compare_sync_chunk_ids(&[0x80, 0xff], &[0x81]),
            Ordering::Less
        );
        assert_eq!(
            compare_sync_chunk_ids(&[0x80, 0], &[0x80, 0xff]),
            Ordering::Less
        );
        assert_eq!(
            compare_sync_chunk_ids(&[0x7f, 0], &[0x7f, 0xff]),
            Ordering::Greater
        );
    }

    #[test]
    fn test_sync_boundaries_distinguish_empty_id_and_sentinels() {
        let positions = [
            SyncChunkBoundary::Start,
            SyncChunkBoundary::ChunkId(Bytes::new()),
            SyncChunkBoundary::ChunkId(Bytes::from([0x80].as_slice())),
            SyncChunkBoundary::ChunkId(Bytes::from([0x80, 0].as_slice())),
            SyncChunkBoundary::ChunkId(Bytes::from([0x80, 0xff].as_slice())),
            SyncChunkBoundary::ChunkId(Bytes::from([0xff].as_slice())),
            SyncChunkBoundary::ChunkId(Bytes::from([0xff, 0].as_slice())),
            SyncChunkBoundary::ChunkId(Bytes::from([0x7f].as_slice())),
            SyncChunkBoundary::ChunkId(Bytes::from([0].as_slice())),
            SyncChunkBoundary::End,
        ];
        for (left_index, left) in positions.iter().enumerate() {
            for (right_index, right) in positions.iter().enumerate() {
                assert_eq!(left.cmp(right), left_index.cmp(&right_index));
                assert_eq!(left.partial_cmp(right), Some(left.cmp(right)));
                if let SyncChunkBoundary::ChunkId(id) = right {
                    assert_eq!(left.cmp_chunk_id(id), left.cmp(right));
                }
            }
        }
    }
}
