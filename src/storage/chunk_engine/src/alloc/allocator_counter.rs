use super::super::*;
use std::sync::atomic::{AtomicU64, Ordering};

#[derive(Default)]
pub struct AllocatorCounter {
    pub chunk_size: Size,
    pub allocated_chunks: AtomicU64,
    pub reserved_chunks: AtomicU64,
    pub position_count: AtomicU64,
    pub position_rc: AtomicU64,
    /// Number of groups where all 256 slots are occupied.
    pub full_groups: AtomicU64,
    /// Number of groups that are partially used (1–255 slots occupied).
    pub active_groups: AtomicU64,
    /// Number of groups that have been fallocated but are fully empty (0 slots used),
    /// waiting to be handed out to the chunk allocator.
    pub empty_groups: AtomicU64,
}

#[derive(Default, Clone, Copy, PartialEq, Eq, Debug)]
#[repr(C)]
pub struct UsedSize {
    pub allocated_size: Size,
    pub reserved_size: Size,
    /// Distinct positions with live in-memory Chunk objects.
    pub position_count: u64,
    /// Number of live Chunk objects, independent of their Arc strong counts.
    pub position_rc: u64,
    /// Number of fully occupied groups for this chunk size.
    pub full_groups: u64,
    /// Number of partially used groups for this chunk size.
    pub active_groups: u64,
    /// Number of fallocated-but-empty groups waiting to be used.
    pub empty_groups: u64,
}

impl std::ops::Add for UsedSize {
    type Output = Self;

    fn add(self, rhs: Self) -> Self {
        UsedSize {
            allocated_size: self.allocated_size + rhs.allocated_size,
            reserved_size: self.reserved_size + rhs.reserved_size,
            position_count: self.position_count + rhs.position_count,
            position_rc: self.position_rc + rhs.position_rc,
            full_groups: self.full_groups + rhs.full_groups,
            active_groups: self.active_groups + rhs.active_groups,
            empty_groups: self.empty_groups + rhs.empty_groups,
        }
    }
}

impl std::iter::Sum for UsedSize {
    fn sum<I: Iterator<Item = Self>>(iter: I) -> Self {
        let mut s = UsedSize::default();
        for i in iter {
            s = s + i;
        }
        s
    }
}

impl AllocatorCounter {
    pub fn new(chunk_size: Size) -> Self {
        Self {
            chunk_size,
            ..Default::default()
        }
    }

    pub fn allocated_chunks(&self) -> u64 {
        self.allocated_chunks.load(Ordering::Acquire)
    }

    pub fn reserved_chunks(&self) -> u64 {
        self.reserved_chunks.load(Ordering::Acquire)
    }

    pub(crate) fn reserved_size(&self) -> Size {
        self.reserved_chunks() * self.chunk_size
    }

    pub fn used_size(&self) -> UsedSize {
        UsedSize {
            allocated_size: self.allocated_chunks() * self.chunk_size,
            reserved_size: self.reserved_size(),
            position_count: self.position_count.load(Ordering::Acquire),
            position_rc: self.position_rc.load(Ordering::Acquire),
            full_groups: self.full_groups.load(Ordering::Acquire),
            active_groups: self.active_groups.load(Ordering::Acquire),
            empty_groups: self.empty_groups.load(Ordering::Acquire),
        }
    }

    pub fn init(
        &self,
        allocated_count: u64,
        reserved_count: u64,
        full_groups: u64,
        active_groups: u64,
        empty_groups: u64,
    ) {
        self.allocated_chunks
            .store(allocated_count, Ordering::Release);
        self.reserved_chunks
            .store(reserved_count, Ordering::Release);
        self.full_groups.store(full_groups, Ordering::Release);
        self.active_groups.store(active_groups, Ordering::Release);
        self.empty_groups.store(empty_groups, Ordering::Release);
    }

    /// Called when a new group is fallocated and added to the empty pool.
    pub fn on_group_fallocated(&self) {
        self.allocated_chunks
            .fetch_add(GroupState::TOTAL_BITS as u64, Ordering::SeqCst);
        self.reserved_chunks
            .fetch_add(GroupState::TOTAL_BITS as u64, Ordering::SeqCst);
        self.empty_groups.fetch_add(1, Ordering::SeqCst);
    }

    /// Called when a group is deallocated (returned to the OS / unallocated pool).
    pub fn on_group_deallocated(&self) {
        self.allocated_chunks
            .fetch_sub(GroupState::TOTAL_BITS as u64, Ordering::SeqCst);
        self.reserved_chunks
            .fetch_sub(GroupState::TOTAL_BITS as u64, Ordering::SeqCst);
        self.empty_groups.fetch_sub(1, Ordering::SeqCst);
    }

    /// Called when an empty group is taken from the pool and the first chunk is allocated from it.
    /// Transitions: empty → active.
    pub fn on_group_empty_to_active(&self) {
        self.empty_groups.fetch_sub(1, Ordering::SeqCst);
        self.active_groups.fetch_add(1, Ordering::SeqCst);
    }

    /// Called when an active group becomes fully occupied.
    /// Transitions: active → full.
    pub fn on_group_active_to_full(&self) {
        self.active_groups.fetch_sub(1, Ordering::SeqCst);
        self.full_groups.fetch_add(1, Ordering::SeqCst);
    }

    /// Called when a chunk is deallocated from a full group, making it active again.
    /// Transitions: full → active.
    pub fn on_group_full_to_active(&self) {
        self.full_groups.fetch_sub(1, Ordering::SeqCst);
        self.active_groups.fetch_add(1, Ordering::SeqCst);
    }

    /// Called when the last chunk in an active group is freed, making it empty.
    /// Transitions: active → empty.
    pub fn on_group_active_to_empty(&self) {
        self.active_groups.fetch_sub(1, Ordering::SeqCst);
        self.empty_groups.fetch_add(1, Ordering::SeqCst);
    }

    pub fn allocate_chunk(&self) {
        self.reserved_chunks.fetch_sub(1, Ordering::SeqCst);
    }

    pub fn deallocate_chunk(&self) {
        self.reserved_chunks.fetch_add(1, Ordering::SeqCst);
    }
}
