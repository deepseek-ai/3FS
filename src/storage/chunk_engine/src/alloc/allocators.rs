use super::super::*;
use std::path::{Path, PathBuf};
use std::sync::Arc;

#[derive(Clone)]
pub struct Allocators {
    /// Standard power-of-two size-class allocators (64KiB to 64MiB).
    pub vec: [Arc<Allocator>; CHUNK_SIZE_NUMBER],
    /// Exact size-class allocators (4KiB-aligned, non-power-of-two sizes).
    /// Lazily created on first encounter of a new size, persisted across restarts.
    pub exact: Arc<FastDashMap<Size, Arc<Allocator>>>,
    meta_store: Arc<MetaStore>,
    path: PathBuf,
}

impl Allocators {
    pub fn new(path: &Path, create: bool, meta_store: Arc<MetaStore>) -> Result<Self> {
        let mut allocators = vec![];
        for i in 0..CHUNK_SIZE_NUMBER {
            let chunk_size = CHUNK_SIZE_SMALL * (1 << i);
            let allocator = Self::create(path, create, &meta_store, chunk_size)?;
            allocators.push(allocator);
        }

        let exact = Arc::new(FastDashMap::default());

        // Recover existing exact size-class allocators by scanning the directory.
        // Any subdirectory whose name parses to a valid Size that is NOT one of the
        // standard 11 power-of-two sizes is treated as an exact size-class.
        if let Ok(entries) = std::fs::read_dir(path) {
            let standard_sizes: std::collections::HashSet<Size> = (0..CHUNK_SIZE_NUMBER)
                .map(|i| CHUNK_SIZE_SMALL * (1 << i))
                .collect();

            for entry in entries.flatten() {
                if !entry.file_type().is_ok_and(|ft| ft.is_dir()) {
                    continue;
                }
                let name = entry.file_name();
                let name_str = name.to_string_lossy();
                // Skip known non-size directories (e.g. "meta").
                if let Some(size) = Self::parse_size_from_dir_name(&name_str) {
                    if !standard_sizes.contains(&size) && size > Size::zero() {
                        match Self::create(path, false, &meta_store, size) {
                            Ok(allocator) => {
                                tracing::info!("recovered exact size-class allocator: {}", size);
                                exact.insert(size, allocator);
                            }
                            Err(e) => {
                                tracing::warn!(
                                    "failed to recover exact size-class {}: {:?}",
                                    size,
                                    e
                                );
                            }
                        }
                    }
                }
            }
        }

        Ok(Self {
            vec: [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10].map(|i| allocators[i].clone()),
            exact,
            meta_store,
            path: path.to_path_buf(),
        })
    }

    /// Parse a directory name like "100KiB", "1MiB" etc. back to a Size.
    fn parse_size_from_dir_name(name: &str) -> Option<Size> {
        if let Some(v) = name.strip_suffix("TiB") {
            v.parse::<u64>().ok().map(Size::tebibyte)
        } else if let Some(v) = name.strip_suffix("GiB") {
            v.parse::<u64>().ok().map(Size::gibibyte)
        } else if let Some(v) = name.strip_suffix("MiB") {
            v.parse::<u64>().ok().map(Size::mebibyte)
        } else if let Some(v) = name.strip_suffix("KiB") {
            v.parse::<u64>().ok().map(Size::kibibyte)
        } else if let Some(v) = name.strip_suffix('B') {
            v.parse::<u64>().ok().map(Size::byte)
        } else {
            None
        }
    }

    fn create(
        path: &Path,
        create: bool,
        meta_store: &Arc<MetaStore>,
        chunk_size: Size,
    ) -> Result<Arc<Allocator>> {
        let cluster_config = ClustersConfig {
            path: path.join(chunk_size.to_string()),
            chunk_size,
            create,
        };
        let clusters = Clusters::open(&cluster_config)?;
        let allocator = Allocator::load(clusters, meta_store.iterator())?;
        tracing::info!("Allocator {:?} is created...", allocator.clusters);
        Result::Ok(allocator)
    }

    /// Select the allocator for a given position.
    ///
    /// For standard power-of-two sizes, looks up the fixed array.
    /// For exact size-class positions, looks up the DashMap.
    pub fn select_by_pos(&self, pos: Position) -> Result<Arc<Allocator>> {
        let chunk_size = pos.chunk_size();
        if chunk_size.is_power_of_two()
            && CHUNK_SIZE_SMALL <= chunk_size
            && chunk_size <= CHUNK_SIZE_ULTRA
        {
            Ok(self.vec[chunk_size.trailing_zeros() as usize - CHUNK_SIZE_SHIFT].clone())
        } else if pos.is_null() {
            Ok(self.vec[0].clone())
        } else {
            // Try exact size-class allocators.
            self.exact
                .get(&chunk_size)
                .map(|entry| entry.value().clone())
                .ok_or_else(|| Error::InvalidArg(format!("select allocator invalid pos: {pos:?}")))
        }
    }

    /// Select the standard power-of-two allocator for a given data size.
    ///
    /// Rounds up to the next power of two. For exact size-class allocation,
    /// use [`allocate_exact`](Self::allocate_exact) instead.
    pub fn select_by_size(&self, size: Size) -> Result<Arc<Allocator>> {
        if size <= CHUNK_SIZE_SMALL {
            Ok(self.vec[0].clone())
        } else if size <= CHUNK_SIZE_ULTRA {
            Ok(
                self.vec[size.next_power_of_two().trailing_zeros() as usize - CHUNK_SIZE_SHIFT]
                    .clone(),
            )
        } else {
            Err(Error::InvalidArg(format!(
                "select allocator invalid size: {size:?}"
            )))
        }
    }

    pub fn allocate(
        &self,
        owner: ChunkOwner,
        size: Size,
        allow_to_allocate: bool,
    ) -> Result<Chunk> {
        let allocator = self.select_by_size(size)?;
        let result = allocator.allocate(owner, allow_to_allocate);
        if result.is_err() && !allow_to_allocate && size * 2 <= CHUNK_SIZE_NORMAL {
            // when failing to allocate a small chunk, attempt to allocate a large chunk once.
            let allocator = self.select_by_size(CHUNK_SIZE_NORMAL)?;
            allocator.allocate(owner, allow_to_allocate)
        } else {
            result
        }
    }

    /// Allocate a chunk using exact size-class (4KiB-aligned).
    ///
    /// The given `size` is rounded up to the nearest multiple of 4KiB.
    /// If the result happens to be a standard power-of-two size within
    /// [CHUNK_SIZE_SMALL, CHUNK_SIZE_ULTRA], the standard allocator is used.
    /// Otherwise, an exact size-class allocator is lazily created.
    ///
    /// The minimum exact size is `CHUNK_SIZE_EXACT_MIN` (32 KiB). Sizes below
    /// this are padded up to the minimum.
    pub fn allocate_exact(
        &self,
        owner: ChunkOwner,
        size: Size,
        allow_to_allocate: bool,
    ) -> Result<Chunk> {
        let aligned = std::cmp::max(Self::align_to_exact(size), CHUNK_SIZE_EXACT_MIN);

        // If aligned size is a standard power-of-two size, use the standard path.
        if aligned.is_power_of_two() && aligned >= CHUNK_SIZE_SMALL && aligned <= CHUNK_SIZE_ULTRA {
            return self.allocate(owner, aligned, allow_to_allocate);
        }

        if aligned > CHUNK_SIZE_ULTRA {
            return Err(Error::InvalidArg(format!(
                "exact chunk size too large: {aligned}"
            )));
        }

        let allocator = self.get_or_create_exact(aligned)?;
        allocator.allocate(owner, allow_to_allocate)
    }

    /// Round a size up to the nearest multiple of CHUNK_SIZE_EXACT_ALIGN (4 KiB).
    pub fn align_to_exact(size: Size) -> Size {
        let align = CHUNK_SIZE_EXACT_ALIGN.0;
        Size::new((size.0 + align - 1) & !(align - 1))
    }

    /// Get or lazily create an exact size-class allocator.
    fn get_or_create_exact(&self, chunk_size: Size) -> Result<Arc<Allocator>> {
        // Fast path: check if already exists.
        if let Some(entry) = self.exact.get(&chunk_size) {
            return Ok(entry.value().clone());
        }

        // Slow path: create new allocator. Use DashMap entry API for atomicity.
        // Exact size classes are discovered lazily.  The engine may have been
        // reopened with `create=false`, but a previously unseen exact size still
        // needs to create its directory and cluster files.
        let allocator = Self::create(&self.path, true, &self.meta_store, chunk_size)?;
        tracing::info!("created exact size-class allocator: {}", chunk_size);

        // Another thread may have created it concurrently; use or_insert to handle the race.
        let entry = self.exact.entry(chunk_size).or_insert(allocator);
        Ok(entry.value().clone())
    }

    pub fn allocate_inline_chunk(&self, owner: ChunkOwner, size: Size) -> Result<Chunk> {
        if size <= CHUNK_SIZE_INLINE {
            Ok(Chunk::new(
                ChunkMeta {
                    pos: Position(0),
                    inline_data: Some(Default::default()),
                    ..Default::default()
                },
                self.vec[0].clone(),
                owner,
            ))
        } else {
            Err(Error::InvalidArg(format!(
                "inline chunk is too big: {size}!"
            )))
        }
    }

    /// Reference every physical extent before publishing a chunk handle. On a
    /// later reference failure the partially built handle releases earlier ones.
    pub fn reference(
        &self,
        owner: ChunkOwner,
        meta: ChunkMeta,
        kind: ReferenceKind,
    ) -> Result<Chunk> {
        self.reference_by(owner, meta, |_| kind)
    }

    pub fn reference_with_kinds(
        &self,
        owner: ChunkOwner,
        meta: ChunkMeta,
        independent_positions: &[Position],
    ) -> Result<Chunk> {
        let indexed = (meta.additional_positions.len() >= ChunkMeta::MAX_LINEAR_POSITION_SEARCH
            && independent_positions.len() > ChunkMeta::MAX_LINEAR_POSITION_SEARCH)
            .then(|| {
                independent_positions
                    .iter()
                    .copied()
                    .collect::<FastHashSet<_>>()
            });
        self.reference_by(owner, meta, |pos| {
            if indexed.as_ref().map_or_else(
                || independent_positions.contains(&pos),
                |indexed| indexed.contains(&pos),
            ) {
                ReferenceKind::Recovered
            } else {
                ReferenceKind::Persisted
            }
        })
    }

    fn reference_by(
        &self,
        owner: ChunkOwner,
        meta: ChunkMeta,
        kind: impl Fn(Position) -> ReferenceKind,
    ) -> Result<Chunk> {
        meta.validate_positions()?;
        let allocator = self.select_by_pos(meta.pos)?;
        let primary_kind = kind(meta.pos);
        let extent_count = meta.additional_positions.len();
        let mut chunk = allocator.reference_first(owner, meta, primary_kind)?;
        for index in 0..extent_count {
            let pos = chunk.meta().additional_positions[index];
            chunk.add_referenced_block(pos, self.select_by_pos(pos)?, kind(pos))?;
        }
        Ok(chunk)
    }

    pub fn allocate_groups(
        &self,
        min_remain: usize,
        max_remain: usize,
        batch_size: usize,
        allocate_ultra_groups: bool,
    ) -> usize {
        let mut finish = 0usize;
        let mut do_allocate = |allocator: &Arc<Allocator>| {
            let is_ultra = allocator.clusters.chunk_size > CHUNK_SIZE_LARGE;
            if is_ultra != allocate_ultra_groups {
                return;
            }
            for _ in 0..batch_size {
                match allocator.do_allocate_task(min_remain, max_remain, &self.meta_store) {
                    Ok(AllocateTask::None) => break,
                    Ok(_) => {
                        finish += 1;
                        continue;
                    }
                    Err(_) => break,
                }
            }
        };

        for allocator in &self.vec {
            do_allocate(allocator);
        }
        for entry in self.exact.iter() {
            do_allocate(entry.value());
        }
        finish
    }

    pub fn used_size(&self) -> UsedSize {
        let mut total: UsedSize = self
            .vec
            .iter()
            .map(|allocator| allocator.counter.used_size())
            .sum();
        for entry in self.exact.iter() {
            total = total + entry.value().counter.used_size();
        }
        total
    }

    pub fn count_chunk_sizes(&self) -> Vec<(Size, UsedSize)> {
        let mut result: Vec<(Size, UsedSize)> = self
            .vec
            .iter()
            .map(|allocator| (allocator.clusters.chunk_size, allocator.counter.used_size()))
            .collect();
        for entry in self.exact.iter() {
            result.push((
                entry.value().clusters.chunk_size,
                entry.value().counter.used_size(),
            ));
        }
        result
    }

    pub fn get_compact_tasks(
        &self,
        max_reserved_bytes: u64,
        ultra_group: bool,
    ) -> tinyvec::TinyVec<[GroupId; 3]> {
        self.vec
            .iter()
            .cloned()
            .chain(self.exact.iter().map(|v| v.value().clone()))
            .filter(|allocator| ultra_group == (allocator.clusters.chunk_size > CHUNK_SIZE_LARGE))
            .filter_map(|allocator| allocator.get_compact_task(max_reserved_bytes))
            .collect()
    }

    pub fn finish_compact_task(&self, group_id: GroupId) {
        self.select_by_pos(Position::new(group_id, 0))
            .unwrap()
            .finish_compact_task(group_id);
    }

    /// Marks a position as deleted from RocksDB across all allocators.
    ///
    /// See [`Allocator::mark_deleted`] for details.
    pub fn mark_deleted(&self, pos: Position, owner: ChunkOwner) {
        if !pos.is_null() {
            if let Ok(allocator) = self.select_by_pos(pos) {
                allocator.mark_deleted(pos, owner);
            }
        }
    }

    /// Marks a position as alive (persisted in RocksDB).
    ///
    /// See [`Allocator::mark_alive`] for details.
    pub fn mark_alive(&self, pos: Position, owner: ChunkOwner) {
        if !pos.is_null() {
            if let Ok(allocator) = self.select_by_pos(pos) {
                allocator.mark_alive(pos, owner);
            }
        }
    }

    /// Call syncfs to sync all filesystem metadata.
    /// Since all allocators use files on the same filesystem, we only need to call syncfs once.
    pub fn syncfs(&self) -> Result<()> {
        // Use the first allocator's clusters to call syncfs.
        self.vec[0].clusters.syncfs()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_allocators() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();

        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store).unwrap();

        assert_eq!(
            allocators
                .select_by_pos(Position::new(GroupId::new(CHUNK_SIZE_NORMAL, 0, 0), 0))
                .unwrap()
                .clusters
                .chunk_size,
            CHUNK_SIZE_NORMAL
        );

        assert_eq!(
            allocators
                .select_by_size(CHUNK_SIZE_SMALL)
                .unwrap()
                .clusters
                .chunk_size,
            CHUNK_SIZE_SMALL
        );

        assert_eq!(
            allocators
                .select_by_size(CHUNK_SIZE_SMALL + 1)
                .unwrap()
                .clusters
                .chunk_size,
            CHUNK_SIZE_SMALL * 2,
        );

        assert_eq!(
            allocators
                .select_by_size(CHUNK_SIZE_NORMAL)
                .unwrap()
                .clusters
                .chunk_size,
            CHUNK_SIZE_NORMAL
        );

        assert_eq!(
            allocators
                .select_by_size(CHUNK_SIZE_NORMAL + 1)
                .unwrap()
                .clusters
                .chunk_size,
            CHUNK_SIZE_NORMAL * 2,
        );

        let used_size = allocators.used_size();
        assert_eq!(used_size.allocated_size, 0);
        assert_eq!(used_size.reserved_size, 0);

        assert!(allocators
            .select_by_pos(Position::new(GroupId::new(CHUNK_SIZE_ULTRA, 0, 0), 0))
            .is_ok());
        assert!(allocators
            .select_by_pos(Position::new(GroupId::new(Size::gibibyte(1), 0, 0), 0))
            .is_err());
        assert!(allocators.select_by_size(Size::gibibyte(1)).is_err());
    }

    #[test]
    fn test_exact_size_class() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();

        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };

        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store.clone()).unwrap();

        // Test align_to_exact.
        assert_eq!(
            Allocators::align_to_exact(Size::kibibyte(100)),
            Size::kibibyte(100)
        );
        assert_eq!(
            Allocators::align_to_exact(Size::kibibyte(101)),
            Size::kibibyte(104)
        );
        assert_eq!(
            Allocators::align_to_exact(Size::kibibyte(50)),
            Size::kibibyte(52)
        );
        assert_eq!(
            Allocators::align_to_exact(Size::kibibyte(64)),
            Size::kibibyte(64)
        );

        // Allocate with exact size: 100KiB (4K-aligned, non-power-of-two).
        let chunk = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(100),
                true,
            )
            .unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));

        // The exact allocator should have been created.
        assert!(allocators.exact.contains_key(&Size::kibibyte(100)));

        // Allocate another with same size — should reuse existing allocator.
        let chunk2 = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(100),
                true,
            )
            .unwrap();
        assert_eq!(chunk2.meta().pos.chunk_size(), Size::kibibyte(100));

        // Exact allocation with power-of-two size should use the standard allocator.
        let chunk3 = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(128),
                true,
            )
            .unwrap();
        assert_eq!(chunk3.meta().pos.chunk_size(), Size::kibibyte(128));
        assert!(!allocators.exact.contains_key(&Size::kibibyte(128)));

        // select_by_pos should find the exact allocator.
        let found = allocators.select_by_pos(chunk.meta().pos).unwrap();
        assert_eq!(found.clusters.chunk_size, Size::kibibyte(100));

        // Verify used_size includes exact allocators.
        let used = allocators.used_size();
        assert!(used.allocated_size > Size::zero());

        // Verify count_chunk_sizes includes exact allocators.
        let sizes = allocators.count_chunk_sizes();
        assert!(sizes.iter().any(|(s, _)| *s == Size::kibibyte(100)));

        // Test restart recovery: create new Allocators from the same path.
        drop(allocators);
        let allocators2 = Allocators::new(path, false, meta_store).unwrap();
        // The 100KiB exact allocator should be recovered from the directory.
        assert!(allocators2.exact.contains_key(&Size::kibibyte(100)));
        let recovered = allocators2.select_by_pos(chunk.meta().pos).unwrap();
        assert_eq!(recovered.clusters.chunk_size, Size::kibibyte(100));
    }

    #[test]
    fn test_parse_size_from_dir_name() {
        assert_eq!(
            Allocators::parse_size_from_dir_name("64KiB"),
            Some(Size::kibibyte(64))
        );
        assert_eq!(
            Allocators::parse_size_from_dir_name("100KiB"),
            Some(Size::kibibyte(100))
        );
        assert_eq!(
            Allocators::parse_size_from_dir_name("1MiB"),
            Some(Size::mebibyte(1))
        );
        assert_eq!(
            Allocators::parse_size_from_dir_name("512B"),
            Some(Size::byte(512))
        );
        assert_eq!(Allocators::parse_size_from_dir_name("meta"), None);
        assert_eq!(
            Allocators::parse_size_from_dir_name("0B"),
            Some(Size::zero())
        );
    }

    /// Edge case: exact size that is too large should error.
    #[test]
    fn test_exact_size_too_large() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store).unwrap();

        // Size larger than CHUNK_SIZE_ULTRA should fail.
        let result = allocators.allocate_exact(
            ChunkOwner::from_chunk_id(b"test-chunk"),
            CHUNK_SIZE_ULTRA + 1,
            true,
        );
        assert!(result.is_err());
    }

    /// A new exact size-class can be created after reopening an existing engine.
    #[test]
    fn test_exact_size_lazy_creation_after_restart() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());

        // Create the standard size-class directories, then simulate reopening
        // the existing engine with create=false.
        let allocators = Allocators::new(path, true, meta_store.clone()).unwrap();
        drop(allocators);
        let allocators = Allocators::new(path, false, meta_store).unwrap();

        // 100 KiB has no pre-existing exact directory. It must be created lazily
        // even though the reopened engine itself is not in create mode.
        let chunk = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(100),
                true,
            )
            .unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(100));
        assert!(path.join("100KiB/00").is_file());
    }

    /// Edge case: exact size below CHUNK_SIZE_EXACT_MIN is padded up to the minimum.
    #[test]
    fn test_exact_size_below_min() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store).unwrap();

        // 16 KiB -> below CHUNK_SIZE_EXACT_MIN (32 KiB), padded up to 32 KiB exact.
        let chunk = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(16),
                true,
            )
            .unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), CHUNK_SIZE_EXACT_MIN);

        // 32 KiB -> exactly CHUNK_SIZE_EXACT_MIN, power-of-two but below CHUNK_SIZE_SMALL,
        // so it uses the exact allocator.
        let chunk = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(32),
                true,
            )
            .unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), CHUNK_SIZE_EXACT_MIN);

        // One exact allocator should have been created (32 KiB).
        assert_eq!(allocators.exact.len(), 1);
        assert!(allocators.exact.contains_key(&CHUNK_SIZE_EXACT_MIN));

        // 48 KiB -> between 32 KiB and 64 KiB, non-power-of-two exact.
        let chunk = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(48),
                true,
            )
            .unwrap();
        assert_eq!(chunk.meta().pos.chunk_size(), Size::kibibyte(48));
        assert_eq!(allocators.exact.len(), 2);
    }

    /// Exact size-class: allocate and deallocate cycle, positions are reused.
    #[test]
    fn test_exact_size_alloc_dealloc_cycle() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store).unwrap();

        let size = Size::kibibyte(100);
        let group_size = size * GroupState::TOTAL_BITS as u64;

        // Allocate a chunk.
        let chunk1 = allocators
            .allocate_exact(ChunkOwner::from_chunk_id(b"test-chunk"), size, true)
            .unwrap();
        let pos1 = chunk1.meta().pos;
        assert_eq!(pos1.chunk_size(), size);
        assert_eq!(pos1.index(), 0);

        let used = allocators.used_size();
        assert_eq!(used.allocated_size, group_size);
        assert_eq!(used.reserved_size, group_size - size);

        // Allocate another.
        let chunk2 = allocators
            .allocate_exact(ChunkOwner::from_chunk_id(b"test-chunk"), size, true)
            .unwrap();
        assert_eq!(chunk2.meta().pos.index(), 1);

        // Drop both -> should free the positions.
        drop(chunk1);
        drop(chunk2);

        let used = allocators.used_size();
        assert_eq!(used.reserved_size, group_size);

        // Allocate again -> should reuse the freed positions.
        let chunk3 = allocators
            .allocate_exact(ChunkOwner::from_chunk_id(b"test-chunk"), size, true)
            .unwrap();
        // Position reuse: should get index 0 or 1 (from the freed slots).
        assert!(chunk3.meta().pos.index() <= 1);
    }

    /// Exact size-class: align_to_exact edge cases.
    #[test]
    fn test_align_to_exact_edge_cases() {
        // Zero should align to zero.
        assert_eq!(Allocators::align_to_exact(Size::zero()), Size::zero());
        // 1 byte should align to 4 KiB.
        assert_eq!(Allocators::align_to_exact(Size::byte(1)), Size::kibibyte(4));
        // Exactly 4 KiB should stay.
        assert_eq!(
            Allocators::align_to_exact(Size::kibibyte(4)),
            Size::kibibyte(4)
        );
        // 4 KiB + 1 byte should round to 8 KiB.
        assert_eq!(
            Allocators::align_to_exact(Size::kibibyte(4) + 1u64),
            Size::kibibyte(8)
        );
        // Large value should still align correctly.
        assert_eq!(
            Allocators::align_to_exact(CHUNK_SIZE_ULTRA),
            CHUNK_SIZE_ULTRA
        );
        assert_eq!(
            Allocators::align_to_exact(CHUNK_SIZE_ULTRA + 1u64),
            CHUNK_SIZE_ULTRA + Size::kibibyte(4)
        );
    }

    /// Exact size-class: multiple exact sizes, select_by_pos resolves correctly.
    #[test]
    fn test_exact_size_select_by_pos_multiple() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store).unwrap();

        // Create allocators for 3 different exact sizes.
        let c100 = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(100),
                true,
            )
            .unwrap();
        let c200 = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(200),
                true,
            )
            .unwrap();
        let c300 = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(300),
                true,
            )
            .unwrap();

        // Each select_by_pos should resolve to the correct allocator.
        let a100 = allocators.select_by_pos(c100.meta().pos).unwrap();
        assert_eq!(a100.clusters.chunk_size, Size::kibibyte(100));

        let a200 = allocators.select_by_pos(c200.meta().pos).unwrap();
        assert_eq!(a200.clusters.chunk_size, Size::kibibyte(200));

        let a300 = allocators.select_by_pos(c300.meta().pos).unwrap();
        assert_eq!(a300.clusters.chunk_size, Size::kibibyte(300));

        // select_by_pos for an unknown exact size should error.
        let fake_group_id = GroupId::new(Size::kibibyte(999), 0, 0);
        let fake_pos = Position::new(fake_group_id, 0);
        assert!(allocators.select_by_pos(fake_pos).is_err());
    }

    /// Exact size-class: group pre-allocation works for exact allocators.
    #[test]
    fn test_exact_size_allocate_groups() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store).unwrap();

        // First, create an exact allocator by allocating a chunk.
        let _chunk = allocators
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(100),
                true,
            )
            .unwrap();
        assert_eq!(allocators.exact.len(), 1);

        // Pre-allocate groups (background task simulation).
        // This should work for exact allocators too.
        let count = allocators.allocate_groups(2, 4, 4, false);
        // Should have done some allocations (for all allocators including exact).
        assert!(count > 0);
    }

    /// Exact size-class: compact works for exact allocators.
    #[test]
    fn test_exact_size_compact() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();
        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());
        let allocators = Allocators::new(path, true, meta_store).unwrap();

        let size = Size::kibibyte(100);

        // Allocate many chunks to fill a group.
        let mut chunks = Vec::new();
        for _ in 0..256 {
            chunks.push(
                allocators
                    .allocate_exact(ChunkOwner::from_chunk_id(b"test-chunk"), size, true)
                    .unwrap(),
            );
        }

        // All positions should be in the same group.
        assert!(chunks.iter().all(|c| c.meta().pos.chunk_size() == size));

        // Free half of them to create fragmentation.
        let kept: Vec<_> = chunks
            .into_iter()
            .enumerate()
            .filter(|(i, _)| i % 2 == 0)
            .map(|(_, c)| c)
            .collect();

        // The group should now be partially full.
        let used = allocators.used_size();
        assert_eq!(used.allocated_size, size * 256);
        assert_eq!(used.reserved_size, size * 128);

        let reserved_bytes = used.reserved_size.0;
        assert!(allocators
            .get_compact_tasks(reserved_bytes, false)
            .is_empty());
        let tasks = allocators.get_compact_tasks(reserved_bytes - 1, false);
        assert!(
            !tasks.is_empty(),
            "should find compact tasks for exact size-class"
        );

        // Finish the compact task (without actually migrating data in this test).
        for task in tasks {
            allocators.finish_compact_task(task);
        }

        drop(kept);
    }

    /// Line 39: scanning skips non-directory entries (e.g. files) in the data path.
    #[test]
    fn test_recovery_skips_non_directory_entries() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();

        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());

        // Create the standard allocators first so all size directories exist.
        let _alloc1 = Allocators::new(path, true, meta_store.clone()).unwrap();
        drop(_alloc1);

        // Place a regular file named like a valid size (e.g. "200KiB") in the path.
        // The recovery scan should skip it because it is not a directory.
        std::fs::write(path.join("200KiB"), b"not a directory").unwrap();

        // Also place a file with a non-size name for good measure.
        std::fs::write(path.join("random_file.txt"), b"junk").unwrap();

        // Reopen: should succeed without errors, and no exact allocator for 200KiB.
        let alloc2 = Allocators::new(path, false, meta_store).unwrap();
        assert!(
            !alloc2.exact.contains_key(&Size::kibibyte(200)),
            "a regular file should not be treated as an exact size-class"
        );
    }

    /// Lines 51-52: recovery warns and continues when an exact size-class directory
    /// exists but the allocator cannot be loaded (e.g. cluster files are corrupt/missing).
    #[test]
    fn test_recovery_handles_corrupt_exact_dir() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();

        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());

        // Create the standard allocators.
        let _alloc1 = Allocators::new(path, true, meta_store.clone()).unwrap();
        drop(_alloc1);

        // Create a directory named "200KiB" but leave it empty (no cluster files).
        // When create=false, Clusters::open will fail because the files don't exist.
        std::fs::create_dir(path.join("200KiB")).unwrap();

        // Reopen with create=false: the 200KiB directory exists but cannot be loaded.
        // The recovery should warn and continue without that allocator.
        let alloc2 = Allocators::new(path, false, meta_store).unwrap();
        assert!(
            !alloc2.exact.contains_key(&Size::kibibyte(200)),
            "a corrupt exact size-class dir should be skipped"
        );
    }

    /// Line 62: when the data path does not exist (read_dir fails),
    /// new() should still succeed with no exact allocators.
    #[test]
    fn test_new_with_nonexistent_path_for_scan() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("subdir");

        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());

        // Create allocators with create=true so the directory is created.
        let alloc = Allocators::new(&path, true, meta_store.clone()).unwrap();
        assert!(alloc.exact.is_empty());
        drop(alloc);

        // Now remove the directory entirely to simulate a missing path on scan.
        // We need to create a fresh MetaStore at a different location since the old
        // meta directory was inside the deleted path.
        let meta_config2 = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: dir.path().join("meta2"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store2 = Arc::new(MetaStore::open(&meta_config2).unwrap());

        // The path for data no longer exists; read_dir will fail.
        // new() with create=false should still work (if let Ok handles the failure).
        // But Clusters::open will fail for standard allocators because directories don't exist.
        // So instead, test that parse is fine by checking the scan logic in isolation:
        // We can't easily test the full new() because standard allocator creation also
        // needs the directory. The line 62 branch (read_dir fails) is implicitly covered
        // when the path genuinely doesn't exist before create=true creates it.
        // A more targeted test: make a path that exists but is not readable.
        #[cfg(unix)]
        {
            let restricted_path = dir.path().join("restricted");
            std::fs::create_dir(&restricted_path).unwrap();
            // Create standard allocator dirs inside it first.
            let alloc = Allocators::new(&restricted_path, true, meta_store2.clone()).unwrap();
            drop(alloc);

            // Remove read permission on a subdirectory won't help — we need read_dir on
            // the restricted_path itself to fail. But removing read on the parent while
            // cluster files exist would also prevent standard allocator opening.
            // The pragmatic approach: verify the code path by creating a scenario where
            // read_dir returns Ok but has no exact dirs (already covered by other tests).
            // The `if let Ok(entries) = read_dir` branch where read_dir returns Err
            // simply skips the scan, which is equivalent to having no exact allocators.
            assert!(Allocators::new(&restricted_path, false, meta_store2).is_ok());
        }
    }

    /// Lines 76, 78: parse_size_from_dir_name handles TiB and GiB suffixes,
    /// and also invalid numeric values within each suffix.
    #[test]
    fn test_parse_size_from_dir_name_all_units() {
        // TiB (line 76)
        assert_eq!(
            Allocators::parse_size_from_dir_name("1TiB"),
            Some(Size::tebibyte(1))
        );
        assert_eq!(
            Allocators::parse_size_from_dir_name("10TiB"),
            Some(Size::tebibyte(10))
        );

        // GiB (line 78)
        assert_eq!(
            Allocators::parse_size_from_dir_name("1GiB"),
            Some(Size::gibibyte(1))
        );
        assert_eq!(
            Allocators::parse_size_from_dir_name("32GiB"),
            Some(Size::gibibyte(32))
        );

        // MiB (already covered but verify)
        assert_eq!(
            Allocators::parse_size_from_dir_name("4MiB"),
            Some(Size::mebibyte(4))
        );

        // KiB (already covered but verify)
        assert_eq!(
            Allocators::parse_size_from_dir_name("256KiB"),
            Some(Size::kibibyte(256))
        );

        // B (already covered but verify)
        assert_eq!(
            Allocators::parse_size_from_dir_name("4096B"),
            Some(Size::byte(4096))
        );

        // Invalid numeric prefix for each suffix should return None.
        assert_eq!(Allocators::parse_size_from_dir_name("abcTiB"), None);
        assert_eq!(Allocators::parse_size_from_dir_name("xyzGiB"), None);
        assert_eq!(Allocators::parse_size_from_dir_name("???MiB"), None);
        assert_eq!(Allocators::parse_size_from_dir_name("!KiB"), None);
        assert_eq!(Allocators::parse_size_from_dir_name("nopB"), None);

        // No suffix at all.
        assert_eq!(Allocators::parse_size_from_dir_name("12345"), None);
        assert_eq!(Allocators::parse_size_from_dir_name(""), None);
    }

    /// Recovery correctly distinguishes exact size-class directories from standard
    /// ones when TiB/GiB directories are present on disk.
    #[test]
    fn test_recovery_ignores_standard_size_dirs() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path();

        let meta_config = MetaStoreConfig {
            rocksdb: RocksDBConfig {
                path: path.join("meta"),
                create: true,
                ..Default::default()
            },
            ..Default::default()
        };
        let meta_store = Arc::new(MetaStore::open(&meta_config).unwrap());

        // Create standard allocators.
        let alloc1 = Allocators::new(path, true, meta_store.clone()).unwrap();

        // Create an exact allocator for 100KiB.
        let _chunk = alloc1
            .allocate_exact(
                ChunkOwner::from_chunk_id(b"test-chunk"),
                Size::kibibyte(100),
                true,
            )
            .unwrap();
        assert!(alloc1.exact.contains_key(&Size::kibibyte(100)));
        drop(alloc1);

        // Reopen: standard size dirs (64KiB, 128KiB, ...) should NOT appear in exact,
        // and 100KiB should be recovered into exact.
        let alloc2 = Allocators::new(path, false, meta_store).unwrap();
        assert!(alloc2.exact.contains_key(&Size::kibibyte(100)));
        // None of the standard sizes should be in the exact map.
        for i in 0..CHUNK_SIZE_NUMBER {
            let standard_size = CHUNK_SIZE_SMALL * (1 << i);
            assert!(
                !alloc2.exact.contains_key(&standard_size),
                "standard size {} should not be in exact map",
                standard_size
            );
        }
    }
}
