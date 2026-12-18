use std::hash::BuildHasher;
use std::sync::LazyLock;

// All allocators and handles in the process must use the same seed.
// Fingerprints are never persisted and are rebuilt on engine recovery.
static HASHER: LazyLock<foldhash::quality::RandomState> = LazyLock::new(Default::default);

/// 32-bit in-memory fingerprint of a full engine chunk ID, including its target prefix.
/// This is a probabilistic ownership check, not a persistent ID or allocation
/// generation. Startup recovery separately checks full IDs for conflicting
/// mappings of independent uncommitted positions.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(transparent)]
pub struct ChunkOwner(u32);

impl ChunkOwner {
    pub fn from_chunk_id(chunk_id: &[u8]) -> Self {
        Self(HASHER.hash_one(chunk_id) as u32)
    }
}
