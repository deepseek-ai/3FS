use super::super::*;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};

pub struct Allocator {
    allocator: Mutex<ChunkAllocator>,
    allocating_group: AtomicBool,
    group_allocation_done: Condvar,
    pub counter: Arc<AllocatorCounter>,
    pub clusters: Clusters,
}

impl Allocator {
    pub fn load(clusters: Clusters, it: RocksDBIterator) -> Result<Arc<Allocator>> {
        let counter = Arc::new(AllocatorCounter::new(clusters.chunk_size));
        Ok(Arc::new(Self {
            allocator: Mutex::new(ChunkAllocator::load(
                it,
                counter.clone(),
                clusters.chunk_size,
            )?),
            allocating_group: AtomicBool::new(false),
            group_allocation_done: Condvar::new(),
            counter,
            clusters,
        }))
    }

    pub fn allocate(self: &Arc<Self>, owner: ChunkOwner, allow_to_allocate: bool) -> Result<Chunk> {
        let pos = self.allocate_position_with(owner, allow_to_allocate, |group_id| {
            self.clusters.allocate(group_id)
        })?;
        Ok(Chunk::new(
            ChunkMeta {
                pos,
                ..Default::default()
            },
            self.clone(),
            owner,
        ))
    }

    fn allocate_position_with(
        &self,
        owner: ChunkOwner,
        allow_to_allocate: bool,
        allocate_group: impl FnOnce(GroupId) -> Result<()>,
    ) -> Result<Position> {
        let (mut allocator, task, group_id) = loop {
            let mut allocator = self.allocator.lock().unwrap();
            match allocator.allocate(&self.clusters, owner, false) {
                Ok(pos) => return Ok(pos),
                Err(Error::NoSpace) => {}
                Err(err) => return Err(err),
            }

            if self.allocating_group.load(Ordering::Acquire) {
                drop(self.group_allocation_done.wait(allocator).unwrap());
                continue;
            }
            if !allow_to_allocate {
                return Err(Error::NoSpace);
            }
            self.allocating_group.store(true, Ordering::Release);

            let task = allocator.group_allocator.get_allocate_task(1, usize::MAX);
            let AllocateTask::Allocate(group_id) = task else {
                unreachable!("empty allocator should request group allocation: {task:?}");
            };
            break (allocator, task, group_id);
        };

        drop(allocator);
        let result = allocate_group(group_id);

        allocator = self.allocator.lock().unwrap();
        allocator
            .group_allocator
            .finish_allocate_task(task, result.is_ok());
        self.allocating_group.store(false, Ordering::Release);
        self.group_allocation_done.notify_all();
        result?;

        // Publish and consume the newly allocated group while holding the same lock,
        // so a waking waiter cannot take it first.
        allocator.allocate(&self.clusters, owner, false)
    }

    /// Build only the first extent's guard. This is an intermediate handle:
    /// `Allocators` and `Chunk::clone` must attach all remaining extent guards
    /// before publishing it. Full metadata loads use `Allocators::reference`.
    pub(crate) fn reference_first(
        self: &Arc<Self>,
        owner: ChunkOwner,
        meta: ChunkMeta,
        kind: ReferenceKind,
    ) -> Result<Chunk> {
        self.reference_position(owner, meta.pos, kind)?;
        Ok(Chunk::new(meta, self.clone(), owner))
    }

    pub(crate) fn reference_position(
        &self,
        owner: ChunkOwner,
        pos: Position,
        kind: ReferenceKind,
    ) -> Result<()> {
        if !pos.is_null() {
            self.allocator.lock().unwrap().reference(pos, owner, kind)?;
        }
        Ok(())
    }

    pub fn dereference(&self, pos: Position, owner: ChunkOwner) {
        if !pos.is_null() {
            let mut allocator = self.allocator.lock().unwrap();
            allocator.dereference(pos, owner)
        }
    }

    /// Marks a position as deleted from RocksDB.
    ///
    /// See [`ChunkAllocator::mark_deleted`] for details.
    pub fn mark_deleted(&self, pos: Position, owner: ChunkOwner) {
        if !pos.is_null() {
            let mut allocator = self.allocator.lock().unwrap();
            allocator.mark_deleted(pos, owner)
        }
    }

    /// Marks a position as alive (persisted in RocksDB).
    ///
    /// See [`ChunkAllocator::mark_alive`] for details.
    pub fn mark_alive(&self, pos: Position, owner: ChunkOwner) {
        if !pos.is_null() {
            let mut allocator = self.allocator.lock().unwrap();
            allocator.mark_alive(pos, owner)
        }
    }

    pub fn get_allocate_task(&self, min_remain: usize, max_remain: usize) -> AllocateTask {
        let mut allocator = self.allocator.lock().unwrap();
        allocator
            .group_allocator
            .get_allocate_task(min_remain, max_remain)
    }

    pub fn finish_allocate_task(&self, task: AllocateTask, succ: bool) {
        let mut allocator = self.allocator.lock().unwrap();
        allocator.group_allocator.finish_allocate_task(task, succ);
    }

    pub fn do_allocate_task(
        &self,
        min_remain: usize,
        max_remain: usize,
        meta_store: &MetaStore,
    ) -> Result<AllocateTask> {
        let task = self.get_allocate_task(min_remain, max_remain);

        let result = match task {
            AllocateTask::None => return Ok(task),
            AllocateTask::Allocate(group_id) => (|| {
                self.clusters.allocate(group_id)?;
                meta_store.allocate_group(group_id)
            })(),
            AllocateTask::Deallocate(group_id) => (|| {
                tracing::warn!("deallocate group: {:?}", group_id);
                meta_store.remove_group(group_id)?;
                self.clusters.deallocate(group_id)
            })(),
        };

        self.finish_allocate_task(task, result.is_ok());

        result?;
        Ok(task)
    }

    pub fn get_compact_task(&self, max_reserved_bytes: u64) -> Option<GroupId> {
        let mut allocator = self.allocator.lock().unwrap();
        allocator.get_compact_task(max_reserved_bytes)
    }

    pub fn finish_compact_task(&self, group_id: GroupId) {
        let mut allocator = self.allocator.lock().unwrap();
        allocator.finish_compact_task(group_id)
    }
}

impl Drop for Allocator {
    fn drop(&mut self) {
        tracing::info!("Allocator {:?} is dropping...", self.clusters);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_owner() -> ChunkOwner {
        ChunkOwner::from_chunk_id(b"test-chunk")
    }

    fn create_allocator() -> (tempfile::TempDir, Arc<Allocator>) {
        let dir = tempfile::tempdir().unwrap();
        let clusters = Clusters::open(&ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        })
        .unwrap();
        let meta_store = MetaStore::open(&MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        })
        .unwrap();
        let allocator = Allocator::load(clusters, meta_store.iterator()).unwrap();
        (dir, allocator)
    }

    #[test]
    fn test_allocator() {
        use rand::seq::SliceRandom;
        let dir = tempfile::tempdir().unwrap();

        let cluster_config = ClustersConfig {
            path: dir.path().into(),
            chunk_size: CHUNK_SIZE_NORMAL,
            create: true,
        };
        let clusters = Clusters::open(&cluster_config).unwrap();

        let meta_store_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_store_config).unwrap());

        let allocator = Allocator::load(clusters, meta_store.iterator()).unwrap();

        for _ in 0..10000 {
            let chunk = allocator.allocate(test_owner(), true).unwrap();
            assert_eq!(chunk.meta().pos, Position::new(GroupId::default(), 0));
        }

        const N: usize = 1000;
        let mut chunks = vec![];
        for _ in 0..N {
            let chunk = allocator.allocate(test_owner(), true).unwrap();
            chunks.push(std::sync::Arc::new(chunk));
        }

        {
            let allocator = allocator.allocator.lock().unwrap();
            assert_eq!(allocator.full_groups.len(), N / 256);
            assert_eq!(allocator.active_groups.len(), 1);
            assert_eq!(
                allocator.active_groups.iter().next().unwrap().1.count() as usize,
                N % 256
            );
        }

        const T: usize = 8;
        (0..T)
            .map(|i| {
                let chunks = chunks.clone();
                std::thread::spawn(move || {
                    let mut vec = create_aligned_vec(ALIGN_SIZE);
                    vec.fill(0);
                    for chunk in chunks.iter() {
                        if chunk.meta().pos.index() as usize % T == i {
                            vec.fill(chunk.meta().pos.index());
                            chunk.pwrite(&vec[..], 0, false).unwrap();
                        }
                    }
                })
            })
            .collect::<Vec<_>>()
            .into_iter()
            .for_each(|t| t.join().unwrap());

        chunks.shuffle(&mut rand::rng());

        (0..T)
            .map(|i| {
                let chunks = chunks.clone();
                std::thread::spawn(move || {
                    let mut buf = [0u8; 8];
                    for chunk in chunks.iter() {
                        if chunk.meta().pos.index() as usize % T == i {
                            assert!(chunk.pread(&mut buf, 0, false).is_ok());
                            assert_eq!(buf, [chunk.meta().pos.index(); 8]);
                        }
                    }
                })
            })
            .collect::<Vec<_>>()
            .into_iter()
            .for_each(|t| t.join().unwrap());

        chunks.clear();

        {
            let allocator = allocator.allocator.lock().unwrap();
            assert!(allocator.full_groups.is_empty());
            assert!(allocator.active_groups.is_empty());
        }

        {
            allocator.mark_alive(Position(0), test_owner());
            allocator.mark_deleted(Position(0), test_owner());
        }
    }

    #[test]
    fn test_allocate_group_without_holding_allocator_lock() {
        use std::sync::atomic::AtomicUsize;
        use std::sync::mpsc;
        use std::time::Duration;

        let (_dir, allocator) = create_allocator();

        let allocation_calls = Arc::new(AtomicUsize::new(0));
        let release = Arc::new((Mutex::new(false), Condvar::new()));
        let (started_tx, started_rx) = mpsc::channel();

        let first = {
            let allocator = allocator.clone();
            let allocation_calls = allocation_calls.clone();
            let release = release.clone();
            std::thread::spawn(move || {
                allocator.allocate_position_with(test_owner(), true, |_| {
                    allocation_calls.fetch_add(1, Ordering::Relaxed);
                    started_tx.send(()).unwrap();
                    let (lock, condvar) = &*release;
                    let mut released = lock.lock().unwrap();
                    while !*released {
                        released = condvar.wait(released).unwrap();
                    }
                    Ok(())
                })
            })
        };
        started_rx.recv_timeout(Duration::from_secs(5)).unwrap();

        // The allocation I/O is blocked, but unrelated allocator operations can still lock it.
        let (probe_tx, probe_rx) = mpsc::channel();
        let probe_allocator = allocator.clone();
        let probe = std::thread::spawn(move || {
            probe_allocator.get_compact_task(0);
            probe_tx.send(()).unwrap();
        });
        probe_rx.recv_timeout(Duration::from_secs(5)).unwrap();
        probe.join().unwrap();

        let second = {
            let allocator = allocator.clone();
            let allocation_calls = allocation_calls.clone();
            std::thread::spawn(move || {
                allocator.allocate_position_with(test_owner(), false, |_| {
                    allocation_calls.fetch_add(1, Ordering::Relaxed);
                    panic!("waiter should reuse the in-flight group allocation")
                })
            })
        };

        {
            let (lock, condvar) = &*release;
            *lock.lock().unwrap() = true;
            condvar.notify_one();
        }

        let first_pos = first.join().unwrap().unwrap();
        let second_pos = second.join().unwrap().unwrap();
        assert_eq!(allocation_calls.load(Ordering::Relaxed), 1);
        assert_eq!(first_pos.group_id(), second_pos.group_id());

        allocator.dereference(first_pos, test_owner());
        allocator.dereference(second_pos, test_owner());
    }

    #[test]
    fn test_waiter_retries_failed_group_allocation() {
        use std::sync::atomic::AtomicUsize;
        use std::sync::mpsc;

        let (_dir, allocator) = create_allocator();
        let allocation_calls = Arc::new(AtomicUsize::new(0));
        let release = Arc::new((Mutex::new(false), Condvar::new()));
        let (started_tx, started_rx) = mpsc::channel();

        let first = {
            let allocator = allocator.clone();
            let allocation_calls = allocation_calls.clone();
            let release = release.clone();
            std::thread::spawn(move || {
                allocator.allocate_position_with(test_owner(), true, |_| {
                    allocation_calls.fetch_add(1, Ordering::Relaxed);
                    started_tx.send(()).unwrap();
                    let (lock, condvar) = &*release;
                    let mut released = lock.lock().unwrap();
                    while !*released {
                        released = condvar.wait(released).unwrap();
                    }
                    Err(Error::IoError("injected allocation failure".into()))
                })
            })
        };
        started_rx.recv().unwrap();

        let second = {
            let allocator = allocator.clone();
            let allocation_calls = allocation_calls.clone();
            std::thread::spawn(move || {
                allocator.allocate_position_with(test_owner(), true, |_| {
                    allocation_calls.fetch_add(1, Ordering::Relaxed);
                    Ok(())
                })
            })
        };

        {
            let (lock, condvar) = &*release;
            *lock.lock().unwrap() = true;
            condvar.notify_one();
        }

        assert!(matches!(first.join().unwrap(), Err(Error::IoError(_))));
        let second_pos = second.join().unwrap().unwrap();
        assert_eq!(allocation_calls.load(Ordering::Relaxed), 2);
        allocator.dereference(second_pos, test_owner());
    }

    #[test]
    fn test_allocator_do_allocate_task() {
        let dir = tempfile::tempdir().unwrap();
        const S: Size = CHUNK_SIZE_NORMAL;

        let cluster_config = ClustersConfig {
            path: dir.path().into(),
            chunk_size: S,
            create: true,
        };
        let clusters = Clusters::open(&cluster_config).unwrap();

        let meta_store_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_store_config).unwrap());

        let allocator = Allocator::load(clusters, meta_store.iterator()).unwrap();

        for _ in 0..4 {
            assert!(matches!(
                allocator.do_allocate_task(4, 8, &meta_store).unwrap(),
                AllocateTask::Allocate(_)
            ));
        }
        assert!(matches!(
            allocator.do_allocate_task(4, 8, &meta_store).unwrap(),
            AllocateTask::None
        ));

        let s = allocator.counter.used_size();
        assert_eq!(s.allocated_size, S * GroupState::TOTAL_BITS as u64 * 4);
        assert_eq!(s.reserved_size, S * GroupState::TOTAL_BITS as u64 * 4);

        for _ in 2..4 {
            assert!(matches!(
                allocator.do_allocate_task(1, 2, &meta_store).unwrap(),
                AllocateTask::Deallocate(_)
            ));
        }
        assert!(matches!(
            allocator.do_allocate_task(1, 2, &meta_store).unwrap(),
            AllocateTask::None
        ));

        let s = allocator.counter.used_size();
        assert_eq!(s.allocated_size, S * GroupState::TOTAL_BITS as u64 * 2);
        assert_eq!(s.reserved_size, S * GroupState::TOTAL_BITS as u64 * 2);
    }
}
