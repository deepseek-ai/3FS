use super::super::*;
use std::collections::hash_map::Entry;
use std::collections::BTreeSet;

use std::sync::atomic::Ordering;
use std::sync::Arc;

/// Tracks the state of a chunk position in the allocator.
///
/// Internally stored as a `u32`, combining a reference count with an "alive" flag:
/// - **Bit 31 (highest bit):** Alive flag. `1` means the chunk still exists in RocksDB;
///   `0` means it has been deleted from RocksDB.
/// - **Bits 0–30:** Reference count, supporting up to 2^31 − 1 concurrent references.
///
/// A position is only deallocated (freed for reuse) when **both** conditions are met:
/// 1. The alive flag is `0` (chunk deleted from RocksDB).
/// 2. The reference count is `0` (no in-memory references).
///
/// This design enables LRU eviction at the meta-cache layer: when a cached chunk is
/// evicted, its reference count drops to zero and its tracked state is removed,
/// but its bitmap bit remains reserved, preventing accidental reuse. It is reclaimed after the chunk is
/// explicitly deleted from RocksDB via [`ChunkAllocator::mark_deleted`].
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct PositionState(u32);

impl PositionState {
    /// Bit mask for the alive flag (bit 31).
    const ALIVE_BIT: u32 = 1 << 31;
    /// Bit mask for the reference count (bits 0–30).
    const RC_MASK: u32 = Self::ALIVE_BIT - 1;

    /// Creates a new state with `alive = true` and `rc = 1`.
    ///
    /// Use for positions loaded from RocksDB that are already persisted.
    pub fn new_alive() -> Self {
        Self(Self::ALIVE_BIT | 1)
    }

    /// Creates a new state with `alive = false` and `rc = 1`.
    ///
    /// Use for newly allocated positions that have not yet been committed
    /// to RocksDB. If the chunk is dropped before being committed, the
    /// position is automatically freed for reuse (since `alive = false`
    /// and `rc` will reach `0`).
    pub fn new_pending() -> Self {
        Self(1)
    }

    /// Returns the current reference count (bits 0–30).
    pub fn rc(&self) -> u32 {
        self.0 & Self::RC_MASK
    }

    /// Returns `true` if the chunk is still alive (exists in RocksDB).
    pub fn is_alive(&self) -> bool {
        self.0 & Self::ALIVE_BIT != 0
    }

    /// Marks the chunk as alive (persisted in RocksDB) by setting the alive flag.
    ///
    /// Called after a chunk has been successfully committed to RocksDB.
    pub fn mark_alive(&mut self) {
        self.0 |= Self::ALIVE_BIT;
    }

    /// Marks the chunk as deleted from RocksDB by clearing the alive flag.
    pub fn mark_deleted(&mut self) {
        self.0 &= !Self::ALIVE_BIT;
    }

    /// Increments the reference count by one.
    ///
    /// # Panics
    /// Panics if the reference count would overflow (exceed 2^31 − 1).
    pub fn inc_rc(&mut self) {
        let rc = self.rc();
        assert!(rc < Self::RC_MASK, "reference count overflow");
        self.0 += 1;
    }

    /// Decrements the reference count by one and returns the new count.
    ///
    /// # Panics
    /// Panics if the reference count is already zero.
    pub fn dec_rc(&mut self) -> u32 {
        let rc = self.rc();
        assert!(rc > 0, "reference count underflow");
        self.0 -= 1;
        rc - 1
    }

    /// Returns `true` when the position can be safely deallocated:
    /// both deleted (`alive = false`) and unreferenced (`rc = 0`).
    pub fn should_deallocate(&self) -> bool {
        self.0 == 0
    }
}

pub struct ChunkAllocator {
    pub full_groups: ShardsSet<GroupId>,
    pub active_groups: ShardsMap<GroupId, GroupState>,
    /// Ordered set of active group IDs. Allocation picks the smallest GroupId
    /// (to pack data into lower groups), while compaction picks the largest
    /// GroupId (to free higher groups first).
    pub(super) active_set: BTreeSet<GroupId>,
    pub(super) frozen_groups: ShardsMap<GroupId, GroupState>,
    pub(super) group_allocator: GroupAllocator,
    /// Only positions with in-memory references are tracked here. When the last
    /// reference is dropped, committed positions remain reserved in the bitmap.
    pub(super) position_rc: ShardsMap<Position, TrackedPosition, 256>,
    pub(super) counter: Arc<AllocatorCounter>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct TrackedPosition {
    state: PositionState,
    owner: ChunkOwner,
}

// The 32-bit owner fills the padding of the original (Position, PositionState)
// entry, so ownership tracking does not enlarge hash buckets on 64-bit targets.
#[cfg(target_pointer_width = "64")]
static_assertions::const_assert_eq!(
    std::mem::size_of::<(Position, TrackedPosition)>(),
    std::mem::size_of::<(Position, PositionState)>()
);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ReferenceKind {
    /// Metadata loaded from the committed store.
    Persisted,
    /// Another object referencing a position already held by this chunk ID.
    Shared,
    /// An uncommitted position temporarily reserved during startup recovery.
    Recovered,
}

impl ChunkAllocator {
    pub fn with_chunk_size(chunk_size: Size) -> Self {
        let counter = Arc::new(AllocatorCounter::new(chunk_size));
        Self {
            full_groups: Default::default(),
            active_groups: Default::default(),
            active_set: BTreeSet::new(),
            frozen_groups: Default::default(),
            group_allocator: GroupAllocator::init(counter.clone()),
            position_rc: Default::default(),
            counter,
        }
    }

    pub fn load(
        mut it: RocksDBIterator,
        counter: Arc<AllocatorCounter>,
        chunk_size: Size,
    ) -> Result<Self> {
        let mut full_groups = ShardsSet::with_capacity(4096);
        let mut active_groups = ShardsMap::with_capacity(4096);
        let frozen_groups = ShardsMap::with_capacity(4096);
        let mut active_set = BTreeSet::new();

        let mut allocated_groups = ShardsSet::with_capacity(4096);
        let mut unallocated_groups = ShardsSet::with_capacity(4096);
        let mut current = GroupId::new(chunk_size, 0, 0);

        let mut allocated_count: u64 = 0;
        let mut reserved_count: u64 = 0;

        let prefix = MetaKey::group_bits_chunk_size_prefix(current);
        it.iterate(prefix, |key, value| {
            let group_id = MetaKey::parse_group_bits_key(key)?;
            let group_state = GroupState::from(value)?;

            assert!(
                current <= group_id,
                "current {current:?} > next {group_id:?}"
            );
            while current < group_id {
                unallocated_groups.insert(current);
                current.next();
            }
            current.next();

            allocated_count += GroupState::TOTAL_BITS as u64;
            if group_state.is_empty() {
                allocated_groups.insert(group_id);
                reserved_count += GroupState::TOTAL_BITS as u64;
            } else if group_state.is_full() {
                full_groups.insert(group_id);
            } else {
                reserved_count += GroupState::TOTAL_BITS as u64 - group_state.count() as u64;
                active_set.insert(group_id);
                active_groups.insert(group_id, group_state);
            }

            Ok(())
        })?;

        counter.init(
            allocated_count,
            reserved_count,
            full_groups.len() as u64,
            active_groups.len() as u64,
            allocated_groups.len() as u64,
        );
        let chunk_allocator = ChunkAllocator {
            full_groups,
            active_groups,
            active_set,
            frozen_groups,
            counter: counter.clone(),
            group_allocator: GroupAllocator {
                allocated_groups,
                unallocated_groups,
                next_group_id: current,
                counter,
            },
            position_rc: ShardsMap::with_capacity(1 << 20),
        };

        Ok(chunk_allocator)
    }

    pub fn allocate(
        &mut self,
        clusters: &Clusters,
        owner: ChunkOwner,
        allow_to_allocate: bool,
    ) -> Result<Position> {
        // Pick the smallest GroupId from the active set so that chunks are
        // packed into lower groups, leaving higher groups free for release.
        if let Some(&group_id) = self.active_set.iter().next() {
            let state = self.active_groups.get_mut(&group_id).unwrap();
            let index = state.allocate().unwrap();
            if state.is_full() {
                // active → full
                self.counter.on_group_active_to_full();
                self.full_groups.insert(group_id);
                self.active_groups.remove(&group_id);
                self.active_set.remove(&group_id);
            }
            let pos = Position::new(group_id, index);
            self.reference_pending(pos, owner);
            self.counter.allocate_chunk();
            return Ok(pos);
        }

        // No active groups available; take an empty group from the pool.
        // group_allocator.allocate() removes it from allocated_groups (empty pool).
        let group_id = self.group_allocator.allocate(clusters, allow_to_allocate)?;
        // empty → active
        self.counter.on_group_empty_to_active();
        self.counter.allocate_chunk();
        let state = match self.active_groups.entry(group_id) {
            Entry::Occupied(_) => panic!("should not be active groups: {group_id:?}"),
            Entry::Vacant(entry) => entry.insert(GroupState::empty()),
        };
        let index = state.allocate().unwrap();
        self.active_set.insert(group_id);
        let pos = Position::new(group_id, index);
        self.reference_pending(pos, owner);
        Ok(pos)
    }

    /// Creates a pending position entry (alive = false, rc = 1).
    ///
    /// Used for newly allocated positions that have not yet been committed to
    /// RocksDB. If the chunk is dropped before commit, the position is
    /// automatically freed because `should_deallocate()` returns `true` when
    /// both `alive = false` and `rc = 0`.
    fn reference_pending(&mut self, pos: Position, owner: ChunkOwner) {
        match self.position_rc.entry(pos) {
            Entry::Vacant(entry) => {
                entry.insert(TrackedPosition {
                    state: PositionState::new_pending(),
                    owner,
                });
            }
            Entry::Occupied(_) => panic!("allocated position still has reference state: {pos:?}"),
        }
        self.counter.position_count.fetch_add(1, Ordering::AcqRel);
        self.counter.position_rc.fetch_add(1, Ordering::AcqRel);
    }

    fn is_occupied(&self, pos: Position) -> bool {
        let group_id = pos.group_id();
        if let Some(state) = self.active_groups.get(&group_id) {
            state.check(pos.index())
        } else if let Some(state) = self.frozen_groups.get(&group_id) {
            state.check(pos.index())
        } else {
            self.full_groups.contains(&group_id)
        }
    }

    pub fn reference(
        &mut self,
        pos: Position,
        owner: ChunkOwner,
        kind: ReferenceKind,
    ) -> Result<()> {
        if !self.is_occupied(pos) {
            return Err(Error::MetaError(format!(
                "reference to unallocated position: {pos:?}, owner {owner:?}"
            )));
        }

        let tracked = self.position_rc.get(&pos);
        if let Some(tracked) = tracked {
            assert!(
                tracked.state.rc() > 0,
                "tracked position has no references: {pos:?}"
            );
            if tracked.owner != owner {
                return Err(Error::MetaError(format!(
                    "position owner mismatch: {pos:?}, existing owner {:?}, new owner {owner:?}",
                    tracked.owner
                )));
            }
        }
        match kind {
            ReferenceKind::Persisted if tracked.is_some_and(|p| !p.state.is_alive()) => {
                return Err(Error::MetaError(format!(
                    "persisted reference to uncommitted or deleted position: {pos:?}, owner {owner:?}"
                )));
            }
            ReferenceKind::Shared if tracked.is_none() => {
                return Err(Error::MetaError(format!(
                    "shared reference without a live owner: {pos:?}, owner {owner:?}"
                )));
            }
            ReferenceKind::Recovered if tracked.is_some_and(|p| p.state.is_alive()) => {
                return Err(Error::MetaError(format!(
                    "recovery reference to committed position: {pos:?}, owner {owner:?}"
                )));
            }
            _ => {}
        }

        match self.position_rc.entry(pos) {
            Entry::Occupied(mut entry) => {
                entry.get_mut().state.inc_rc();
            }
            Entry::Vacant(entry) => {
                entry.insert(TrackedPosition {
                    state: if kind == ReferenceKind::Recovered {
                        PositionState::new_pending()
                    } else {
                        PositionState::new_alive()
                    },
                    owner,
                });
                self.counter.position_count.fetch_add(1, Ordering::AcqRel);
            }
        }
        self.counter.position_rc.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }

    pub fn dereference(&mut self, pos: Position, owner: ChunkOwner) {
        let tracked = self.position_rc.get_mut(&pos).unwrap();
        assert_eq!(tracked.owner, owner, "position owner mismatch: {pos:?}");
        let rc = tracked.state.dec_rc();
        let deallocate = tracked.state.should_deallocate();
        self.counter.position_rc.fetch_sub(1, Ordering::AcqRel);
        if rc == 0 {
            self.position_rc.remove(&pos).unwrap();
            self.counter.position_count.fetch_sub(1, Ordering::AcqRel);
        }
        if deallocate {
            self.deallocate(pos);
        }
    }

    /// Marks a referenced position as persisted. Its bitmap bit remains reserved
    /// after the last in-memory reference is released.
    pub fn mark_alive(&mut self, pos: Position, owner: ChunkOwner) {
        let tracked = self.position_rc.get_mut(&pos).unwrap();
        assert_eq!(tracked.owner, owner, "position owner mismatch: {pos:?}");
        tracked.state.mark_alive();
    }

    /// Marks a position as deleted from RocksDB. With no in-memory references,
    /// the bitmap reservation is released immediately; otherwise it is retained
    /// until the last reference is dropped.
    pub fn mark_deleted(&mut self, pos: Position, owner: ChunkOwner) {
        if let Some(tracked) = self.position_rc.get_mut(&pos) {
            assert_eq!(tracked.owner, owner, "position owner mismatch: {pos:?}");
            tracked.state.mark_deleted();
        } else {
            assert!(
                self.is_occupied(pos),
                "deleted position is not allocated: {pos:?}"
            );
            self.deallocate(pos);
        }
    }

    pub fn deallocate(&mut self, pos: Position) {
        let group_id = pos.group_id();
        if let Some(state) = self.active_groups.get_mut(&group_id) {
            state.deallocate(pos.index()).unwrap();
            if state.is_empty() {
                // active → empty
                self.counter.on_group_active_to_empty();
                self.active_groups.remove(&group_id);
                self.active_set.remove(&group_id);
                self.group_allocator.deallocate(group_id);
            }
        } else if let Some(state) = self.frozen_groups.get_mut(&group_id) {
            state.deallocate(pos.index()).unwrap();
            if state.is_empty() {
                // frozen → empty: frozen groups are still counted as active,
                // so decrement active_groups here.
                self.counter.on_group_active_to_empty();
                self.frozen_groups.remove(&group_id);
                self.group_allocator.deallocate(group_id);
            }
        } else if self.full_groups.contains(&group_id) {
            // full → active
            self.counter.on_group_full_to_active();
            let mut state = GroupState::full();
            state.deallocate(pos.index()).unwrap();
            self.active_set.insert(group_id);
            self.active_groups.insert(group_id, state);
            self.full_groups.remove(&group_id);
        } else {
            unreachable!(
                "deallocate position failed! not found this position: {:?}",
                pos
            );
        }
        self.counter.deallocate_chunk();
    }

    pub fn get_compact_task(&mut self, max_reserved_bytes: u64) -> Option<GroupId> {
        if self.counter.reserved_size() <= Size::new(max_reserved_bytes) {
            return None;
        }

        // Pick the largest GroupId so that compaction frees higher groups first,
        // concentrating live data into lower groups.
        if let Some(&group_id) = self.active_set.iter().next_back() {
            self.active_set.remove(&group_id);
            let state = self.active_groups.remove(&group_id).unwrap();
            // active → frozen: frozen groups are still counted as active
            // so that full + active + empty covers all allocated disk space.
            self.frozen_groups.insert(group_id, state);
            return Some(group_id);
        }

        None
    }

    pub fn finish_compact_task(&mut self, group_id: GroupId) {
        if let Some(state) = self.frozen_groups.remove(&group_id) {
            // frozen → active (compact aborted or failed).
            // No counter change needed: frozen groups are still counted as active.
            self.active_set.insert(group_id);
            self.active_groups.insert(group_id, state);
            tracing::info!("finish compact task and move back {:?}", group_id);
        } else {
            // compact completed successfully: all chunks were migrated and the group
            // was already returned to the empty pool via deallocate() calls above.
            tracing::info!("finish compact task successful!");
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_owner() -> ChunkOwner {
        ChunkOwner::from_chunk_id(b"test-chunk")
    }

    fn create_allocator() -> (tempfile::TempDir, Clusters, ChunkAllocator) {
        let dir = tempfile::tempdir().unwrap();
        let clusters = Clusters::open(&ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        })
        .unwrap();
        let allocator = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);
        (dir, clusters, allocator)
    }

    #[test]
    fn test_reload_same_owner_rejects_other_owner_without_mutation() {
        let (_dir, clusters, mut alloc) = create_allocator();
        let owner = ChunkOwner::from_chunk_id(b"prefix-a/chunk");
        let other = ChunkOwner::from_chunk_id(b"prefix-b/chunk");
        let pos = alloc.allocate(&clusters, owner, true).unwrap();
        alloc.mark_alive(pos, owner);

        // A metadata-cache miss may reload a chunk still held by the hot cache.
        alloc
            .reference(pos, owner, ReferenceKind::Persisted)
            .unwrap();
        assert_eq!(alloc.position_rc.get(&pos).unwrap().state.rc(), 2);
        let before = *alloc.position_rc.get(&pos).unwrap();
        for kind in [
            ReferenceKind::Persisted,
            ReferenceKind::Shared,
            ReferenceKind::Recovered,
        ] {
            assert!(matches!(
                alloc.reference(pos, other, kind),
                Err(Error::MetaError(_))
            ));
            assert_eq!(*alloc.position_rc.get(&pos).unwrap(), before);
            assert_eq!(alloc.counter.position_rc.load(Ordering::Acquire), 2);
            assert_eq!(alloc.counter.position_count.load(Ordering::Acquire), 1);
        }

        alloc.mark_deleted(pos, owner);
        // Old readers can still clone the deleted chunk, but metadata cannot reload it.
        alloc.reference(pos, owner, ReferenceKind::Shared).unwrap();
        assert!(matches!(
            alloc.reference(pos, owner, ReferenceKind::Persisted),
            Err(Error::MetaError(_))
        ));
        alloc.dereference(pos, owner);
        alloc.dereference(pos, owner);
        assert!(alloc.is_occupied(pos));
        // Another owner cannot allocate a position pinned by the remaining reader.
        let other_pos = alloc.allocate(&clusters, other, true).unwrap();
        assert_ne!(other_pos, pos);
        alloc.dereference(pos, owner);
        assert!(!alloc.is_occupied(pos));
        assert!(alloc.position_rc.get(&pos).is_none());
        let reused = alloc.allocate(&clusters, other, true).unwrap();
        assert_eq!(reused, pos);
        assert_eq!(alloc.position_rc.get(&reused).unwrap().owner, other);
        alloc.dereference(reused, other);
        alloc.dereference(other_pos, other);
        assert_eq!(alloc.counter.position_count.load(Ordering::Acquire), 0);
        assert_eq!(alloc.counter.position_rc.load(Ordering::Acquire), 0);
    }

    #[test]
    fn test_duplicate_allocation_does_not_replace_owner_or_reference_state() {
        let (_dir, clusters, mut alloc) = create_allocator();
        let owner = test_owner();
        let other = ChunkOwner::from_chunk_id(b"other-chunk");
        let pos = alloc.allocate(&clusters, owner, true).unwrap();
        let before = *alloc.position_rc.get(&pos).unwrap();
        let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            alloc.reference_pending(pos, other);
        }));
        assert!(result.is_err());
        assert_eq!(*alloc.position_rc.get(&pos).unwrap(), before);
        assert_eq!(alloc.counter.position_count.load(Ordering::Acquire), 1);
        assert_eq!(alloc.counter.position_rc.load(Ordering::Acquire), 1);
        alloc.dereference(pos, owner);
    }

    #[test]
    fn test_owner_checks_precede_lifecycle_mutation() {
        let (_dir, clusters, mut alloc) = create_allocator();
        let owner = test_owner();
        let other = ChunkOwner::from_chunk_id(b"other-chunk");
        let pos = alloc.allocate(&clusters, owner, true).unwrap();
        let before = *alloc.position_rc.get(&pos).unwrap();
        for operation in [
            ChunkAllocator::mark_alive,
            ChunkAllocator::mark_deleted,
            ChunkAllocator::dereference,
        ] {
            assert!(std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                operation(&mut alloc, pos, other);
            }))
            .is_err());
            assert_eq!(*alloc.position_rc.get(&pos).unwrap(), before);
            assert_eq!(alloc.counter.position_rc.load(Ordering::Acquire), 1);
        }
        alloc.dereference(pos, owner);
    }

    #[test]
    fn test_recovery_reserves_pending_position_until_final_reference() {
        let (_dir, clusters, mut alloc) = create_allocator();
        let owner = test_owner();
        let pos = alloc.allocate(&clusters, owner, true).unwrap();
        // Startup restores the bitmap before recovering independent uncommitted writes.
        alloc.position_rc.remove(&pos).unwrap();
        alloc.counter.position_count.fetch_sub(1, Ordering::AcqRel);
        alloc.counter.position_rc.fetch_sub(1, Ordering::AcqRel);

        alloc
            .reference(pos, owner, ReferenceKind::Recovered)
            .unwrap();
        assert!(!alloc.position_rc.get(&pos).unwrap().state.is_alive());
        assert!(matches!(
            alloc.reference(pos, owner, ReferenceKind::Persisted),
            Err(Error::MetaError(_))
        ));
        alloc.reference(pos, owner, ReferenceKind::Shared).unwrap();
        alloc.dereference(pos, owner);
        assert!(alloc.is_occupied(pos));
        alloc.dereference(pos, owner);
        assert!(!alloc.is_occupied(pos));
        assert!(alloc.position_rc.is_empty());
        assert_eq!(alloc.counter.position_count.load(Ordering::Acquire), 0);
        assert_eq!(alloc.counter.position_rc.load(Ordering::Acquire), 0);
    }

    #[test]
    fn test_recovery_cannot_reference_committed_position() {
        let (_dir, clusters, mut alloc) = create_allocator();
        let owner = test_owner();
        let pos = alloc.allocate(&clusters, owner, true).unwrap();
        alloc.mark_alive(pos, owner);
        assert!(matches!(
            alloc.reference(pos, owner, ReferenceKind::Recovered),
            Err(Error::MetaError(_))
        ));
        assert_eq!(alloc.position_rc.get(&pos).unwrap().state.rc(), 1);
        alloc.dereference(pos, owner);
        alloc.mark_deleted(pos, owner);
    }

    #[test]
    fn test_reference_rejects_unallocated_position_without_mutation() {
        let mut alloc = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);
        for kind in [
            ReferenceKind::Persisted,
            ReferenceKind::Shared,
            ReferenceKind::Recovered,
        ] {
            assert!(matches!(
                alloc.reference(Position::default(), test_owner(), kind),
                Err(Error::MetaError(_))
            ));
        }
        assert!(alloc.position_rc.is_empty());
        assert_eq!(alloc.counter.position_count.load(Ordering::Acquire), 0);
        assert_eq!(alloc.counter.position_rc.load(Ordering::Acquire), 0);
    }

    #[test]
    fn test_chunk_allocator() {
        let dir = tempfile::tempdir().unwrap();

        let config = ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        };

        let clusters = Clusters::open(&config).unwrap();
        let mut chunk_allocator = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);
        assert!(chunk_allocator.active_groups.is_empty());
        assert!(chunk_allocator.active_set.is_empty());
        assert!(chunk_allocator.full_groups.is_empty());

        // Allocate 63 slots: group stays active.
        for i in 0..63 {
            let pos = chunk_allocator
                .allocate(&clusters, test_owner(), true)
                .unwrap();
            assert_eq!(pos, Position::new(GroupId::default(), i as _));
        }
        assert_eq!(chunk_allocator.active_groups.len(), 1);
        assert_eq!(chunk_allocator.active_set.len(), 1);

        // Allocate slot 63.
        let pos = chunk_allocator
            .allocate(&clusters, test_owner(), true)
            .unwrap();
        assert_eq!(pos, Position::new(GroupId::default(), 63));
        assert_eq!(chunk_allocator.active_groups.len(), 1);
        // Group is still active (64/256), still in active_set.
        assert_eq!(chunk_allocator.active_set.len(), 1);

        let used_size = chunk_allocator.counter.used_size();
        assert_eq!(
            used_size.allocated_size,
            CHUNK_SIZE_NORMAL * GroupState::TOTAL_BITS
        );
        assert_eq!(
            used_size.reserved_size,
            CHUNK_SIZE_NORMAL * (GroupState::TOTAL_BITS - 64)
        );

        // Fill the rest: group becomes full.
        for i in 64..GroupState::TOTAL_BITS {
            let pos = chunk_allocator
                .allocate(&clusters, test_owner(), true)
                .unwrap();
            assert_eq!(pos, Position::new(GroupId::default(), i as _));
        }
        assert!(chunk_allocator.active_groups.is_empty());
        assert!(chunk_allocator.active_set.is_empty());
        assert_eq!(chunk_allocator.full_groups.len(), 1);
    }

    #[test]
    #[should_panic(expected = "not found this position")]
    fn test_chunk_invalid_deallocate() {
        let mut allocator = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);
        allocator.deallocate(Position::default());
    }

    #[test]
    fn test_position_state_basic() {
        let mut ps = PositionState::new_alive();
        assert!(ps.is_alive());
        assert_eq!(ps.rc(), 1);
        assert!(!ps.should_deallocate());

        // Increment rc.
        ps.inc_rc();
        assert_eq!(ps.rc(), 2);
        assert!(ps.is_alive());
        assert!(!ps.should_deallocate());

        // Decrement rc.
        assert_eq!(ps.dec_rc(), 1);
        assert_eq!(ps.rc(), 1);
        assert!(!ps.should_deallocate());

        // Mark deleted while rc > 0.
        ps.mark_deleted();
        assert!(!ps.is_alive());
        assert_eq!(ps.rc(), 1);
        assert!(!ps.should_deallocate());

        // Decrement to 0: now should_deallocate.
        assert_eq!(ps.dec_rc(), 0);
        assert!(ps.should_deallocate());
    }

    #[test]
    fn test_position_state_alive_rc_zero() {
        let mut ps = PositionState::new_alive();
        // rc 1 -> 0, still alive.
        ps.dec_rc();
        assert_eq!(ps.rc(), 0);
        assert!(ps.is_alive());
        assert!(!ps.should_deallocate());
    }

    #[test]
    fn test_position_state_mark_deleted_then_deref() {
        let mut ps = PositionState::new_alive();
        ps.inc_rc(); // rc = 2
        ps.mark_deleted();
        assert!(!ps.is_alive());
        assert_eq!(ps.rc(), 2);

        ps.dec_rc(); // rc = 1
        assert!(!ps.should_deallocate());

        ps.dec_rc(); // rc = 0
        assert!(ps.should_deallocate());
    }

    #[test]
    #[should_panic(expected = "reference count overflow")]
    fn test_position_state_rc_overflow() {
        let mut ps = PositionState(PositionState::RC_MASK);
        ps.inc_rc();
    }

    #[test]
    #[should_panic(expected = "reference count underflow")]
    fn test_position_state_rc_underflow() {
        let mut ps = PositionState::new_alive();
        ps.dec_rc(); // rc 1 -> 0
        ps.dec_rc(); // should panic
    }

    #[test]
    fn test_mark_deleted_deferred_deallocation() {
        let dir = tempfile::tempdir().unwrap();
        let config = ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        };
        let clusters = Clusters::open(&config).unwrap();
        let mut alloc = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);

        // Allocate a position (pending: alive=false, rc=1).
        let pos = alloc.allocate(&clusters, test_owner(), true).unwrap();
        assert_eq!(alloc.position_rc.len(), 1);
        assert!(!alloc.position_rc.get(&pos).unwrap().state.is_alive());

        // Simulate commit: mark alive.
        alloc.mark_alive(pos, test_owner());
        assert!(alloc.position_rc.get(&pos).unwrap().state.is_alive());

        // Add a second reference.
        alloc
            .reference(pos, test_owner(), ReferenceKind::Persisted)
            .unwrap();
        assert_eq!(alloc.position_rc.get(&pos).unwrap().state.rc(), 2);

        // Mark deleted while references still exist.
        alloc.mark_deleted(pos, test_owner());
        assert!(!alloc.position_rc.get(&pos).unwrap().state.is_alive());
        // Position is NOT deallocated yet.
        assert_eq!(alloc.position_rc.len(), 1);

        // Drop one reference: rc 2 -> 1, still not deallocated.
        alloc.dereference(pos, test_owner());
        assert_eq!(alloc.position_rc.len(), 1);

        // Drop last reference: rc 1 -> 0, now deallocated.
        alloc.dereference(pos, test_owner());
        assert_eq!(alloc.position_rc.len(), 0);
    }

    #[test]
    fn test_mark_deleted_immediate_deallocation() {
        let dir = tempfile::tempdir().unwrap();
        let config = ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        };
        let clusters = Clusters::open(&config).unwrap();
        let mut alloc = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);

        // Allocate, mark alive, then dereference so rc -> 0, alive stays true.
        let pos = alloc.allocate(&clusters, test_owner(), true).unwrap();
        alloc.mark_alive(pos, test_owner());
        alloc.dereference(pos, test_owner());
        // No owner or reference-count entry remains, but the slot stays reserved.
        assert!(alloc.position_rc.is_empty());
        assert!(alloc.is_occupied(pos));
        assert_eq!(alloc.counter.position_count.load(Ordering::Acquire), 0);

        // Now mark_deleted with rc already 0 -> immediate deallocation.
        alloc.mark_deleted(pos, test_owner());
        assert_eq!(alloc.position_rc.len(), 0);
        assert!(!alloc.is_occupied(pos));
    }

    #[test]
    fn test_dereference_alive_keeps_bitmap_only() {
        let dir = tempfile::tempdir().unwrap();
        let config = ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        };
        let clusters = Clusters::open(&config).unwrap();
        let mut alloc = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);

        // Allocate (pending: alive=false, rc=1), then mark alive.
        let pos = alloc.allocate(&clusters, test_owner(), true).unwrap();
        alloc.mark_alive(pos, test_owner());
        assert_eq!(alloc.position_rc.len(), 1);

        // Dereference to rc=0 while alive: drop tracking, retain the bitmap bit.
        alloc.dereference(pos, test_owner());
        assert!(alloc.position_rc.is_empty());
        assert!(alloc.is_occupied(pos));
        assert!(matches!(
            alloc.reference(pos, test_owner(), ReferenceKind::Shared),
            Err(Error::MetaError(_))
        ));
        assert!(alloc.position_rc.is_empty());

        // The position should NOT have been returned to the group (still full/active).
        // We can re-reference it later without re-allocation.
        alloc
            .reference(pos, test_owner(), ReferenceKind::Persisted)
            .unwrap();
        assert_eq!(alloc.position_rc.get(&pos).unwrap().state.rc(), 1);
    }

    #[test]
    fn test_pending_position_auto_freed() {
        let dir = tempfile::tempdir().unwrap();
        let config = ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        };
        let clusters = Clusters::open(&config).unwrap();
        let mut alloc = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);

        // Allocate (pending: alive=false, rc=1).
        let pos = alloc.allocate(&clusters, test_owner(), true).unwrap();
        assert!(!alloc.position_rc.get(&pos).unwrap().state.is_alive());

        // Dereference without ever marking alive: auto-freed.
        alloc.dereference(pos, test_owner());
        assert_eq!(alloc.position_rc.len(), 0);
    }

    #[test]
    #[should_panic(expected = "deleted position is not allocated")]
    fn test_mark_deleted_unallocated_position() {
        let mut alloc = ChunkAllocator::with_chunk_size(CHUNK_SIZE_NORMAL);
        alloc.mark_deleted(Position::default(), test_owner());
    }
}
