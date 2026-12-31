use super::super::*;
use crate::cxx::ffi;
use std::cell::RefCell;
use std::io::IoSlice;
use std::sync::{Arc, LazyLock};

pub struct Chunk {
    meta: ChunkMeta,
    allocator: Arc<Allocator>,
    owner: ChunkOwner,
    additional_blocks: Vec<ChunkBlock>,
}

/// An independently pinned physical allocation. Metadata versions may share blocks,
/// but each block is released only after its last reader/writer and committed owner.
struct ChunkBlock {
    pos: Position,
    allocator: Arc<Allocator>,
    owner: ChunkOwner,
}

impl Drop for ChunkBlock {
    fn drop(&mut self) {
        self.allocator.dereference(self.pos, self.owner);
    }
}

pub type ChunkArc = Arc<Chunk>;

static ZERO: LazyLock<AlignedBuffer> = LazyLock::new(|| {
    let mut vec = create_aligned_vec(CHUNK_SIZE_ULTRA);
    vec.fill(0);
    vec
});

fn zero_padding(len: usize) -> &'static [u8] {
    &ZERO[..len]
}

fn record_update_read_error<T>(result: Result<T>, req: &mut UpdateReq) -> Result<T> {
    result.map_err(|error| {
        if matches!(error, Error::IoError(_)) {
            req.out_io_error_source = UpdateIoErrorSource::StoredDataRead as u8;
        }
        error
    })
}

impl Chunk {
    thread_local! {
        static BUFFER: RefCell<AlignedBuffer> = RefCell::new(create_aligned_vec(CHUNK_SIZE_ULTRA));
    }

    pub(crate) fn new(meta: ChunkMeta, allocator: Arc<Allocator>, owner: ChunkOwner) -> Self {
        Self {
            meta,
            allocator,
            owner,
            additional_blocks: Vec::new(),
        }
    }

    pub(crate) fn add_referenced_block(
        &mut self,
        pos: Position,
        allocator: Arc<Allocator>,
        kind: ReferenceKind,
    ) -> Result<()> {
        allocator.reference_position(self.owner, pos, kind)?;
        self.additional_blocks.push(ChunkBlock {
            pos,
            allocator,
            owner: self.owner,
        });
        Ok(())
    }

    fn blocks(&self) -> impl Iterator<Item = (Position, &Arc<Allocator>)> {
        std::iter::once((self.meta.pos, &self.allocator))
            .filter(|(pos, _)| !pos.is_null())
            .chain(
                self.additional_blocks
                    .iter()
                    .map(|block| (block.pos, &block.allocator)),
            )
    }

    /// Owner fingerprint, independent of metadata versions and LRU residency.
    pub fn owner(&self) -> ChunkOwner {
        self.owner
    }

    pub fn meta(&self) -> &ChunkMeta {
        &self.meta
    }

    pub fn is_inline(&self) -> bool {
        self.meta.is_inline()
    }

    pub fn capacity(&self) -> u32 {
        self.meta.capacity()
    }

    pub fn update_meta(
        &mut self,
        req: &UpdateReq,
        is_remove: bool,
        old_access_timestamp: AccessTimestamp,
    ) {
        self.meta.chunk_ver = req.out_commit_ver;
        self.meta.chain_ver = req.chain_ver;
        self.meta.last_request_id = req.last_request_id;
        self.meta.last_client_low = req.last_client_low;
        self.meta.last_client_high = req.last_client_high;
        if req.desired_tag.is_empty() {
            self.meta.etag = ETag::from(self.meta.checksum.to_le_bytes().as_slice());
        } else {
            self.meta.etag = req.desired_tag.into();
        }
        self.meta.uncommitted = true;
        if !is_remove {
            self.meta.timestamp = ChunkMeta::now();
            let new_ts = if req.access_timestamp != 0 {
                AccessTimestamp::from_u64(req.access_timestamp)
            } else {
                let now_secs = AccessTimestamp::now_secs();
                AccessTimestamp::new(now_secs, now_secs)
            };
            // Take the component-wise max of the old chunk's access_timestamp and
            // the new value so that neither primary_ts nor secondary_ts ever goes
            // backward.  For new chunks old_access_timestamp is default (0).
            self.meta.access_timestamp = old_access_timestamp.component_max(new_ts);
        }
    }

    pub fn update_access_timestamp(
        &mut self,
        access_timestamp: AccessTimestamp,
        access_count: u32,
    ) {
        self.meta.access_timestamp = access_timestamp;
        self.meta.access_count = access_count;
    }

    pub fn set_chain_ver(&mut self, chain_ver: u32) {
        self.meta.chain_ver = chain_ver;
    }

    pub fn set_committed(&mut self) {
        self.meta.uncommitted = false;
    }

    /// Copy a disk chunk to new positions. Inline chunks have no disk data to relocate.
    pub fn copy_chunk(&self, allocators: &Allocators) -> Result<Chunk> {
        self.copy_chunk_with_write_bytes(allocators, None, &mut 0)
    }

    pub(crate) fn copy_chunk_with_write_bytes(
        &self,
        allocators: &Allocators,
        source_group: Option<GroupId>,
        write_bytes: &mut u64,
    ) -> Result<Chunk> {
        if self.is_inline() {
            return Err(Error::InvalidArg(
                "cannot relocate an inline chunk to a disk position".into(),
            ));
        }
        // A 64 KiB tail is added by the fixed-size growth path (and by the
        // first legacy doubling). Preserve the layout for future small writes.
        if self
            .additional_blocks
            .last()
            .is_some_and(|block| block.pos.chunk_size() == CHUNK_SIZE_SMALL)
        {
            return self.copy_extents(source_group, write_bytes);
        }

        // 1. allocate new chunk.
        let mut new_chunk =
            allocators.allocate_exact(self.owner, Size::from(self.capacity()), true)?;

        // 2. copy meta.
        new_chunk.meta = ChunkMeta {
            pos: new_chunk.meta.pos,
            additional_positions: Default::default(),
            ..self.meta.clone()
        };

        // 3. copy data + zero-fill tail in a single pwrite so the full slot
        //    is in written-extent state (eliminates unwritten extents).
        let capacity = new_chunk.capacity() as usize;
        Self::BUFFER.with(|v| {
            let mut vec = v.borrow_mut();
            let len = self.meta.len.next_multiple_of(ALIGN_SIZE.into()) as usize;
            self.pread(&mut vec[..len], 0, false)?;
            // Zero-fill from data end to capacity.
            vec[len..capacity].fill(0);
            let buf = &vec[..capacity];
            *write_bytes += buf.len() as u64;
            new_chunk.pwrite(buf, 0, false)
        })?;

        Ok(new_chunk)
    }

    fn copy_extents(&self, source_group: Option<GroupId>, write_bytes: &mut u64) -> Result<Chunk> {
        let mut new_chunk = self.clone();
        Self::BUFFER.with(|buffer| {
            let mut buffer = buffer.borrow_mut();
            let mut offset = 0;
            for (index, (pos, allocator)) in self.blocks().enumerate() {
                let capacity = pos.chunk_size().0 as usize;
                let len = (self.meta.len as usize)
                    .saturating_sub(offset)
                    .min(capacity);
                offset += capacity;
                if source_group.is_some_and(|group| pos.group_id() != group) {
                    continue;
                }
                let mut replacement = allocator.allocate(self.owner, true)?;
                let buf = &mut buffer[..capacity];
                if len != 0 {
                    let aligned_len = len.next_multiple_of(ALIGN_SIZE.into());
                    allocator
                        .clusters
                        .pread(pos, &mut buf[..aligned_len], 0, false)?;
                }
                buf[len..].fill(0);
                *write_bytes += capacity as u64;
                replacement.pwrite(buf, 0, false)?;

                // The slots share an allocator. Transfer the new reference to
                // the layout and let replacement drop the superseded reference.
                if index == 0 {
                    std::mem::swap(&mut new_chunk.meta.pos, &mut replacement.meta.pos);
                } else {
                    new_chunk.meta.additional_positions[index - 1] = replacement.meta.pos;
                    std::mem::swap(
                        &mut new_chunk.additional_blocks[index - 1].pos,
                        &mut replacement.meta.pos,
                    );
                }
            }
            Result::Ok(())
        })?;
        Ok(new_chunk)
    }

    pub fn copy_on_write(
        &self,
        data: &[u8],
        req: &mut UpdateReq,
        allow_to_allocate: bool,
        allocators: &Allocators,
    ) -> Result<Chunk> {
        let offset = req.offset;
        let checksum = req.checksum;
        let is_syncing = req.is_syncing;
        let is_put = req.is_put;
        let use_normal_fd = req.use_normal_fd;
        let is_shrinking_truncate = !is_syncing
            && !is_put
            && req.is_truncate
            && !req.is_extend
            && data.is_empty()
            && offset < self.meta.len;

        // 1. allocate new chunk.
        // For syncing or put (replace) writes, the chunk length is determined entirely
        // by the current write; old content is not preserved.
        let new_len = if is_syncing || is_put {
            offset + data.len() as u32
        } else if is_shrinking_truncate {
            // Keep only the requested prefix in a new position so later appends
            // cannot overwrite data still needed by readers of the old version.
            offset
        } else {
            std::cmp::max(self.meta.len, offset + data.len() as u32)
        };
        let begin = std::time::Instant::now();
        // Replacement capacity depends only on the resulting logical length.
        // Append growth is handled separately by retaining and adding extents.
        let mut new_chunk = if req.exact_chunk_size {
            allocators.allocate_exact(self.owner, Size::from(new_len), allow_to_allocate)?
        } else {
            allocators.allocate(self.owner, Size::from(new_len), allow_to_allocate)?
        };
        let begin2 = std::time::Instant::now();
        let latency = begin2.duration_since(begin).as_micros() as _;
        req.allocate_times = 1;
        req.allocate_latency = latency;
        req.copy_on_write_times = 1;

        // 2. write data.
        // All paths assemble a full-capacity buffer and write it in a single
        // pwrite so that the entire slot is in written-extent state (no unwritten
        // extents, which lets the filesystem merge extents and reduce metadata).
        let capacity = new_chunk.capacity() as usize;
        let skip_read =
            is_syncing || is_put || (offset == 0 && data.len() >= self.meta.len as usize);
        Self::BUFFER.with(|v| {
            let mut vec = v.borrow_mut();
            if !skip_read {
                if !req.without_checksum {
                    let crc32c = crc_fast::crc32_iscsi(data);
                    if checksum != crc32c {
                        req.out_checksum_mismatch_source =
                            ChecksumMismatchSource::IncomingWrite as u8;
                        req.out_checksum_mismatch_expected = checksum;
                        req.out_checksum_mismatch_actual = crc32c;
                        return Err(Error::ChecksumMismatch(format!(
                            "checksum mismatch in copy_on_write: calculated={:08X}, provided={:08X}",
                            crc32c, checksum
                        )));
                    }
                }

                // aligned read.
                let len = self.meta.len.next_multiple_of(ALIGN_SIZE.into());
                let begin = std::time::Instant::now();
                let read_result = self.pread(&mut vec[..len as usize], 0, use_normal_fd);
                record_update_read_error(read_result, req)?;
                let latency = std::time::Instant::now().duration_since(begin).as_micros() as u64;
                if len != 0 {
                    req.pread_times += self.io_count(0, len as usize);
                    req.pread_latency += latency;
                }
                req.copy_on_write_read_times = self.io_count(0, len as usize);
                req.copy_on_write_read_bytes = len as u64;
                req.copy_on_write_read_latency = latency;

                // Verify old chunk data integrity before merging.
                let old_crc32c = crc_fast::crc32_iscsi(&vec[..self.meta.len as usize]);
                if old_crc32c != self.meta.checksum {
                    req.out_checksum_mismatch_source =
                        ChecksumMismatchSource::StoredDataRead as u8;
                    req.out_checksum_mismatch_expected = self.meta.checksum;
                    req.out_checksum_mismatch_actual = old_crc32c;
                    return Err(Error::ChecksumMismatch(format!(
                        "copy_on_write: old chunk checksum mismatch: calculated={:08X}, stored={:08X}",
                        old_crc32c, self.meta.checksum
                    )));
                }
            }

            if skip_read && offset == 0 {
                // Fast path: data starts at 0 and fully replaces old content.
                // Assemble data + zero tail into buffer and write the full capacity.
                vec[..data.len()].copy_from_slice(data);
                vec[data.len()..capacity].fill(0);
                let begin = std::time::Instant::now();
                new_chunk.pwrite(&vec[..capacity], 0, use_normal_fd)?;
                let latency = std::time::Instant::now().duration_since(begin).as_micros() as u64;
                req.pwrite_times += 1;
                req.pwrite_latency += latency;
            } else {
                if skip_read {
                    // For put/syncing: zero-fill everything before offset since
                    // we didn't read old data.
                    if offset > 0 {
                        vec[..offset as usize].fill(0);
                    }
                } else if self.meta.len < offset {
                    vec[self.meta.len as usize..offset as usize].fill(0);
                }
                vec[offset as usize..][..data.len()].copy_from_slice(data);
                // Clear the capacity tail, including any data discarded by truncate.
                vec[new_len as usize..capacity].fill(0);
                let begin = std::time::Instant::now();
                new_chunk.pwrite(&vec[..capacity], 0, use_normal_fd)?;
                let latency = std::time::Instant::now().duration_since(begin).as_micros() as u64;
                req.pwrite_times += 1;
                req.pwrite_latency += latency;
            };

            if skip_read && offset == 0 {
                req.checksum_reuse = 1;
                new_chunk.meta.update_checksums_for_rewrite(data);
                if !req.without_checksum && checksum != new_chunk.meta.checksum {
                    req.out_checksum_mismatch_source =
                        ChecksumMismatchSource::IncomingWrite as u8;
                    req.out_checksum_mismatch_expected = checksum;
                    req.out_checksum_mismatch_actual = new_chunk.meta.checksum;
                    return Err(Error::ChecksumMismatch(format!(
                        "checksum mismatch in copy_on_write: calculated={:08X}, provided={:08X}",
                        new_chunk.meta.checksum, checksum
                    )));
                }
            } else {
                // Either we read old data (!skip_read) and merged in-buffer,
                // or skip_read with offset > 0 (e.g. is_put with offset) where
                // the full content (zeros + data) is in the buffer.
                req.checksum_recalculate = 1;
                new_chunk
                    .meta
                    .update_checksums_for_rewrite(&vec[..new_len as usize]);
            }
            Result::Ok(())
        })?;
        let latency = std::time::Instant::now().duration_since(begin2).as_micros() as u64;
        req.copy_on_write_latency = latency;

        Ok(new_chunk)
    }

    /// Grow a chunk without copying any existing data.
    /// All allocations are pinned before writing, so errors release only new blocks.
    pub fn append_growing(
        &mut self,
        data: &[u8],
        req: &mut UpdateReq,
        allocators: &Allocators,
        allow_to_allocate: bool,
    ) -> Result<()> {
        let new_len = req
            .offset
            .checked_add(req.length)
            .filter(|len| *len as u64 <= CHUNK_SIZE_ULTRA.0)
            .ok_or_else(|| Error::InvalidArg("chunk length exceeds maximum capacity".into()))?;
        let old_capacity = self.capacity();
        let mut capacity = old_capacity;
        let use_64kib_extents = req.uses_64kib_extents();
        while capacity < new_len {
            let size = if use_64kib_extents {
                CHUNK_SIZE_SMALL
            } else {
                Size::from(capacity)
            };
            let begin = std::time::Instant::now();
            // Allocate from the selected size class without the oversized fallback.
            let block = allocators
                .select_by_size(size)?
                .allocate(self.owner, allow_to_allocate)?;
            req.allocate_times += 1;
            req.allocate_latency += begin.elapsed().as_micros() as u64;
            capacity += block.capacity();
            self.append_disk_block(block);
        }
        // Initialize newly allocated capacity, including its padding, in the same
        // writes as the append. Existing logical bytes are never copied.
        self.safe_write_impl(data, req, capacity > old_capacity)
    }

    fn append_disk_block(&mut self, mut block: Chunk) {
        debug_assert!(block.additional_blocks.is_empty());
        debug_assert!(block.owner == self.owner && !block.is_inline());
        // Transfer the allocation's reference to this layout.
        let pos = std::mem::replace(&mut block.meta.pos, Position::null());
        self.meta.additional_positions.push(pos);
        self.additional_blocks.push(ChunkBlock {
            pos,
            allocator: block.allocator.clone(),
            owner: block.owner,
        });
    }

    /// Replace only modified 64 KiB slots and slots that cannot be shared with
    /// the fixed-size layout. This also isolates a shortened partial last slot.
    pub(crate) fn rewrite_64kib_extents(
        &self,
        data: &[u8],
        req: &mut UpdateReq,
        allocators: &Allocators,
        allow_to_allocate: bool,
        pending_tail: Option<Position>,
    ) -> Result<Chunk> {
        let begin = std::time::Instant::now();
        if !data.is_empty() {
            Self::verify_rewrite_checksum(
                crc_fast::crc32_iscsi(data),
                req.checksum,
                ChecksumMismatchSource::IncomingWrite,
                req,
            )?;
        }

        let old_len = self.meta.len as usize;
        let offset = req.offset as usize;
        let end = offset + data.len();
        let new_len = if req.is_truncate && !req.is_extend && data.is_empty() {
            offset
        } else {
            old_len.max(end)
        };
        let kept_len = old_len.min(new_len);
        let needs_old_data = kept_len > 0 && (offset > 0 || end < kept_len);
        let old_checksums = self.meta.fragment_checksums.as_slice();
        let read_all = needs_old_data && old_checksums.len() != old_len.div_ceil(FRAGMENT_SIZE);
        let allocator = allocators.select_by_size(CHUNK_SIZE_SMALL)?;
        let mut old_blocks = self
            .blocks()
            .scan(0, |offset, (pos, allocator)| {
                let start = *offset;
                *offset += pos.chunk_size().0 as usize;
                Some((start, pos, allocator))
            })
            .peekable();

        let new_chunk = Self::BUFFER.with(|buffer| -> Result<Chunk> {
            let mut buffer = buffer.borrow_mut();
            if read_all {
                let len = old_len.next_multiple_of(ALIGN_SIZE.into());
                self.read_for_64kib_rewrite(&mut buffer[..len], 0, None, req)?;
                Self::verify_rewrite_checksum(
                    crc_fast::crc32_iscsi(&buffer[..old_len]),
                    self.meta.checksum,
                    ChecksumMismatchSource::StoredDataRead,
                    req,
                )?;
            }

            let mut new_chunk: Option<Chunk> = None;
            let mut recalculated = false;
            for index in 0..new_len.div_ceil(FRAGMENT_SIZE).max(1) {
                let start = index * FRAGMENT_SIZE;
                let fragment_len = (new_len - start).min(FRAGMENT_SIZE);
                let old_fragment_len = old_len.saturating_sub(start).min(FRAGMENT_SIZE);
                let write_start = start.max(offset);
                let write_end = (start + fragment_len).min(end);
                let has_write = write_start < write_end;

                while old_blocks.peek().is_some_and(|(block_start, pos, _)| {
                    block_start + pos.chunk_size().0 as usize <= start
                }) {
                    old_blocks.next();
                }
                let old_block = old_blocks
                    .peek()
                    .and_then(|&(block_start, pos, allocator)| {
                        (block_start == start && pos.chunk_size() == CHUNK_SIZE_SMALL)
                            .then_some((pos, allocator))
                    });
                let scratch = &mut buffer[start..start + FRAGMENT_SIZE];
                let reuse = old_block.filter(|(pos, _)| {
                    !has_write
                        && fragment_len != 0
                        && fragment_len == old_fragment_len
                        && Some(*pos) != pending_tail
                });
                let (block, checksum) = if let Some((pos, allocator)) = reuse {
                    let checksum = if read_all {
                        crc_fast::crc32_iscsi(&scratch[..fragment_len])
                    } else {
                        old_checksums[index]
                    };
                    let meta = ChunkMeta {
                        pos,
                        ..Default::default()
                    };
                    (
                        allocator.reference_first(self.owner, meta, ReferenceKind::Shared)?,
                        checksum,
                    )
                } else {
                    let preserved = fragment_len.min(old_fragment_len);
                    let keep_old = preserved > 0
                        && (!has_write || write_start > start || write_end < start + preserved);
                    if keep_old && !read_all {
                        let len = old_fragment_len.next_multiple_of(ALIGN_SIZE.into());
                        self.read_for_64kib_rewrite(&mut scratch[..len], start, old_block, req)?;
                        Self::verify_rewrite_checksum(
                            crc_fast::crc32_iscsi(&scratch[..old_fragment_len]),
                            old_checksums[index],
                            ChecksumMismatchSource::StoredDataRead,
                            req,
                        )?;
                    }
                    let zero_start = if keep_old { preserved } else { 0 };
                    scratch[zero_start..].fill(0);
                    if has_write {
                        scratch[write_start - start..write_end - start]
                            .copy_from_slice(&data[write_start - offset..write_end - offset]);
                    }

                    let begin = std::time::Instant::now();
                    let block = allocator.allocate(self.owner, allow_to_allocate)?;
                    req.allocate_times += 1;
                    req.allocate_latency += begin.elapsed().as_micros() as u64;
                    let begin = std::time::Instant::now();
                    block.pwrite(scratch, 0, req.use_normal_fd)?;
                    req.pwrite_times += 1;
                    req.pwrite_latency += begin.elapsed().as_micros() as u64;
                    recalculated |= fragment_len != 0;
                    (block, crc_fast::crc32_iscsi(&scratch[..fragment_len]))
                };

                let chunk = match &mut new_chunk {
                    Some(chunk) => {
                        chunk.append_disk_block(block);
                        chunk
                    }
                    None => new_chunk.insert(block),
                };
                if fragment_len != 0 {
                    chunk.meta.fragment_checksums.push(checksum);
                    chunk.meta.checksum = if fragment_len == FRAGMENT_SIZE {
                        crc32c_combine_full_fragment(chunk.meta.checksum, checksum)
                    } else {
                        crc32c_combine(chunk.meta.checksum, checksum, fragment_len)
                    };
                }
            }
            let mut chunk = new_chunk.expect("disk layout has at least one extent");
            chunk.meta.len = new_len as u32;
            req.checksum_recalculate += u64::from(recalculated || read_all);
            req.checksum_combine += u64::from(new_len != 0);
            Ok(chunk)
        })?;
        req.copy_on_write_times += 1;
        req.copy_on_write_latency += begin.elapsed().as_micros() as u64;
        Ok(new_chunk)
    }

    fn read_for_64kib_rewrite(
        &self,
        buffer: &mut [u8],
        offset: usize,
        block: Option<(Position, &Arc<Allocator>)>,
        req: &mut UpdateReq,
    ) -> Result<()> {
        let begin = std::time::Instant::now();
        let (result, times) = if let Some((pos, allocator)) = block {
            (
                allocator.clusters.pread(pos, buffer, 0, req.use_normal_fd),
                1,
            )
        } else {
            (
                self.pread(buffer, offset as u32, req.use_normal_fd),
                self.io_count(offset as u32, buffer.len()),
            )
        };
        record_update_read_error(result, req)?;
        let latency = begin.elapsed().as_micros() as u64;
        req.pread_times += times;
        req.pread_latency += latency;
        req.copy_on_write_read_times += times;
        req.copy_on_write_read_bytes += buffer.len() as u64;
        req.copy_on_write_read_latency += latency;
        Ok(())
    }

    pub(crate) fn verify_rewrite_checksum(
        actual: u32,
        expected: u32,
        source: ChecksumMismatchSource,
        req: &mut UpdateReq,
    ) -> Result<()> {
        if actual != expected {
            req.out_checksum_mismatch_source = source as u8;
            req.out_checksum_mismatch_expected = expected;
            req.out_checksum_mismatch_actual = actual;
            return Err(Error::ChecksumMismatch(format!(
                "64 KiB rewrite checksum mismatch: calculated={actual:08X}, expected={expected:08X}"
            )));
        }
        Ok(())
    }

    pub fn safe_write(&mut self, data: &[u8], req: &mut UpdateReq) -> Result<()> {
        self.safe_write_impl(data, req, false)
    }

    /// Initialize a newly allocated slot, writing data and zero padding together.
    /// Writing the full capacity converts unwritten extents to written state,
    /// allowing the filesystem to merge extents. Padding after the logical data
    /// is excluded from the chunk length and checksums.
    pub(crate) fn write_new(&mut self, data: &[u8], req: &mut UpdateReq) -> Result<()> {
        assert!(!self.is_inline());
        assert_eq!(self.meta.len, 0);
        self.safe_write_impl(data, req, true)
    }

    fn safe_write_impl(
        &mut self,
        data: &[u8],
        req: &mut UpdateReq,
        fill_remaining: bool,
    ) -> Result<()> {
        let offset = req.offset;
        let checksum = req.checksum;
        let use_normal_fd = req.use_normal_fd;

        if req.is_truncate && !req.is_extend && offset < self.meta.len {
            return Err(Error::InvalidArg(
                "shrinking truncate requires copy-on-write".into(),
            ));
        }

        // Verify caller-provided checksum matches actual data.
        if !data.is_empty() && !req.without_checksum {
            let actual_crc = crc_fast::crc32_iscsi(data);
            if actual_crc != checksum {
                req.out_checksum_mismatch_source = ChecksumMismatchSource::IncomingWrite as u8;
                req.out_checksum_mismatch_expected = checksum;
                req.out_checksum_mismatch_actual = actual_crc;
                return Err(Error::ChecksumMismatch(format!(
                    "checksum mismatch in safe_write: calculated={:08X}, provided={:08X}",
                    actual_crc, checksum
                )));
            }
        }

        if is_aligned_len(self.meta.len)
            && is_aligned_len(offset)
            && (data.is_empty() || is_aligned_buf(data))
        {
            // All segments are aligned, so the caller's data and the shared
            // zero buffer can be written together without copying them.
            let padding = offset.saturating_sub(self.meta.len) as usize;
            let tail = if fill_remaining {
                self.capacity() as usize - offset as usize - data.len()
            } else {
                0
            };
            if !data.is_empty() {
                assert!(self.meta.len <= offset);
            }
            if padding != 0 || !data.is_empty() || tail != 0 {
                let begin = std::time::Instant::now();
                self.pwritev(
                    &mut [
                        IoSlice::new(zero_padding(padding)),
                        IoSlice::new(data),
                        IoSlice::new(zero_padding(tail)),
                    ],
                    self.meta.len,
                    use_normal_fd,
                )?;
                let latency = std::time::Instant::now().duration_since(begin).as_micros() as u64;
                req.pwrite_times += self.io_count(self.meta.len, padding + data.len() + tail);
                req.pwrite_latency += latency;
            }
            if padding != 0 {
                self.meta.update_for_append(&ZERO[..padding])?;
                req.safe_write_truncate_extend = 1;
                req.checksum_combine += 1;
            }

            if !data.is_empty() {
                assert!(offset == self.meta.len);
                self.meta.update_for_append(data)?;
                req.safe_write_direct_append = 1;
                req.checksum_combine += 1;
            }
        } else if self.meta.len < offset + data.len() as u32 {
            // copy to buffer and write.
            assert!(self.meta.len <= offset);
            Self::BUFFER.with(|v| {
                let mut vec = v.borrow_mut();
                let start = self.meta.len & !(ALIGN_SIZE.0 as u32 - 1);
                if start != self.meta.len {
                    req.safe_write_read_tail_times = 1;
                    req.safe_write_read_tail_bytes = ALIGN_SIZE.0;
                    let begin = std::time::Instant::now();
                    let read_result = self.pread(
                        &mut vec[start as usize..][..ALIGN_SIZE.into()],
                        start,
                        use_normal_fd,
                    );
                    record_update_read_error(read_result, req)?;
                    let latency =
                        std::time::Instant::now().duration_since(begin).as_micros() as u64;
                    req.pread_times += 1;
                    req.pread_latency += latency;
                }
                if self.meta.len < offset {
                    req.safe_write_truncate_extend = 1;
                    vec[self.meta.len as usize..offset as usize].fill(0);
                }
                vec[offset as usize..][..data.len()].copy_from_slice(data);
                let new_len = offset as usize + data.len();
                let write_len = if fill_remaining {
                    let capacity = self.capacity() as usize;
                    // Initialize the entire tail once, including the partial
                    // final page, before writing the full slot from this buffer.
                    vec[new_len..capacity].fill(0);
                    capacity
                } else {
                    new_len.next_multiple_of(ALIGN_SIZE.into())
                };
                let begin = std::time::Instant::now();
                self.pwrite(&vec[start as usize..write_len], start, use_normal_fd)?;
                let latency = std::time::Instant::now().duration_since(begin).as_micros() as u64;
                req.pwrite_times += self.io_count(start, write_len - start as usize);
                req.pwrite_latency += latency;
                self.meta
                    .update_for_append(&vec[self.meta.len as usize..new_len])?;
                req.safe_write_indirect_append = 1;
                req.checksum_combine += 1;
                Result::Ok(())
            })?;
        } else {
            assert!(data.is_empty());
        }
        Ok(())
    }

    pub fn copy_inline_chunk(&mut self, data: &[u8], checksum: u32) {
        self.meta.inline_data = Some(data.into());
        self.meta.len = data.len() as _;
        self.meta.checksum = checksum;
        // Inline chunks are at most CHUNK_SIZE_INLINE (8 KiB) and don't need fragment
        // checksums (a single 64 KiB fragment cannot be full). They could have a
        // single fragment checksum, but we leave it empty since inline chunks are
        // stored directly in metadata.
        self.meta.fragment_checksums.clear();
    }

    pub fn pread(&self, buf: &mut [u8], offset: u32, use_normal_fd: bool) -> Result<()> {
        self.check_io_range(offset, buf.len())?;
        let mut remaining = buf;
        let mut skip = offset as usize;
        for (pos, allocator) in self.blocks() {
            let capacity = pos.chunk_size().0 as usize;
            if skip >= capacity {
                skip -= capacity;
                continue;
            }
            let len = remaining.len().min(capacity - skip);
            let (part, rest) = remaining.split_at_mut(len);
            allocator
                .clusters
                .pread(pos, part, skip as u32, use_normal_fd)?;
            remaining = rest;
            skip = 0;
            if remaining.is_empty() {
                break;
            }
        }
        Ok(())
    }

    fn io_count(&self, offset: u32, len: usize) -> u64 {
        if len == 0 {
            return 0;
        }
        let end = offset as usize + len;
        let mut block_start = 0usize;
        let mut count = 0;
        for (pos, _) in self.blocks() {
            let block_end = block_start + pos.chunk_size().0 as usize;
            if block_end > offset as usize {
                count += 1;
            }
            if block_end >= end {
                break;
            }
            block_start = block_end;
        }
        count
    }

    fn check_io_range(&self, offset: u32, len: usize) -> Result<()> {
        if self.is_inline() || offset as u64 + len as u64 > self.capacity() as u64 {
            return Err(Error::InvalidArg("disk I/O exceeds chunk capacity".into()));
        }
        Ok(())
    }

    /// Regenerates fragment checksums for the chunk by reading its data from disk.
    ///
    /// This is a maintenance operation used during metadata migrations. It reads the entire
    /// chunk data, computes fine-grained fragment checksums, and verifies them against the
    /// existing aggregate checksum to ensure data integrity before the upgrade.
    ///
    /// Note: This performs a full chunk read, which can be IO-intensive.
    pub fn regenerate_fragment_checksums(&mut self, chunk_id: &[u8]) -> Result<()> {
        let original_checksum = self.meta.checksum;
        Self::BUFFER.with(|v| {
            let mut vec = v.borrow_mut();
            let len = self.meta.len.next_multiple_of(ALIGN_SIZE.into());
            self.pread(&mut vec[..len as usize], 0, false)?;
            self.meta.update_checksums_for_rewrite(&vec[..self.meta.len as usize]);
            if self.meta.checksum != original_checksum {
                return Err(Error::ChecksumMismatch(format!(
                    "regenerate_fragment_checksums chunk {} checksum mismatch: calculated={:08X}, stored={:08X}",
                    hex::encode_upper(chunk_id),
                    self.meta.checksum, original_checksum
                )));
            }
            Ok(())
        })
    }

    pub fn pwrite(&self, buf: &[u8], offset: u32, use_normal_fd: bool) -> Result<()> {
        self.check_io_range(offset, buf.len())?;
        let mut remaining = buf;
        let mut skip = offset as usize;
        for (pos, allocator) in self.blocks() {
            let capacity = pos.chunk_size().0 as usize;
            if skip >= capacity {
                skip -= capacity;
                continue;
            }
            let len = remaining.len().min(capacity - skip);
            allocator
                .clusters
                .pwrite(pos, &remaining[..len], skip as u32, use_normal_fd)?;
            remaining = &remaining[len..];
            skip = 0;
            if remaining.is_empty() {
                break;
            }
        }
        Ok(())
    }

    fn pwritev<const N: usize>(
        &self,
        bufs: &mut [IoSlice<'_>; N],
        offset: u32,
        use_normal_fd: bool,
    ) -> Result<()> {
        let mut len: usize = bufs.iter().map(|buf| buf.len()).sum();
        self.check_io_range(offset, len)?;
        if self.additional_blocks.is_empty() {
            return self
                .allocator
                .clusters
                .pwritev(self.meta.pos, bufs, offset, use_normal_fd);
        }
        let mut remaining = bufs.as_mut_slice();
        let mut skip = offset as usize;
        for (pos, allocator) in self.blocks() {
            let capacity = pos.chunk_size().0 as usize;
            if skip >= capacity {
                skip -= capacity;
                continue;
            }
            let part_len = len.min(capacity - skip);
            let mut needed = part_len;
            // Splitting at an extent boundary cannot add vectors. Keep the
            // caller's bound on the stack (gap, data, tail: three vectors).
            let mut parts = [IoSlice::new(&[]); N];
            let mut part_count = 0;
            for buf in remaining.iter() {
                let take = needed.min(buf.len());
                if take != 0 {
                    parts[part_count] = IoSlice::new(&buf[..take]);
                    part_count += 1;
                }
                needed -= take;
                if needed == 0 {
                    break;
                }
            }
            allocator.clusters.pwritev(
                pos,
                &mut parts[..part_count],
                skip as u32,
                use_normal_fd,
            )?;
            IoSlice::advance_slices(&mut remaining, part_len);
            len -= part_len;
            skip = 0;
            if len == 0 {
                break;
            }
        }
        Ok(())
    }

    pub fn read_extents(&self) -> Vec<ffi::RawReadExtent> {
        self.blocks()
            .map(|(pos, allocator)| {
                let fd = allocator.clusters.fd_and_offset(pos);
                ffi::RawReadExtent {
                    normal_fd: fd.normal_fd,
                    direct_fd: fd.direct_fd,
                    offset: fd.offset,
                    length: pos.chunk_size().0 as u32,
                }
            })
            .collect()
    }

    pub fn fd_and_offset(&self) -> FdAndOffset {
        self.allocator.clusters.fd_and_offset(self.meta.pos)
    }

    /// Verify chunk data integrity and recover from unwritten extents if needed.
    ///
    /// # Arguments
    /// * `chunk_id` - Chunk identifier for error reporting
    /// * `force_verify` - If true, always read and verify checksum even without unwritten extents
    ///
    /// # Process
    /// 1. Perform a dry run via blkreader to detect unwritten extents
    ///    - Dry run checks extent state without actual I/O
    ///    - Returns `used_fallback=true` if data is fully written (reliable)
    ///    - Returns `used_fallback=false` if unwritten extents exist (needs recovery)
    /// 2. Skip verification if no unwritten extents and `force_verify` is false
    /// 3. For unwritten extents, read directly from block device using blkreader
    ///    - blkreader handles device resolution, Direct I/O, and extent-based reading
    ///    - Global block device cache improves performance for repeated reads
    /// 4. Verify checksum matches metadata
    /// 5. Write recovered data back to file if read from block device
    ///
    /// # Returns
    /// * `Ok(())` - Data is reliable or recovered successfully
    /// * `Err(Error)` - Verification failed
    pub fn verify_data(&self, chunk_id: &[u8], force_verify: bool) -> Result<()> {
        // Read data to verify: from block device for unwritten extents, otherwise from file
        Self::BUFFER.with(|v| {
            let mut vec = v.borrow_mut();
            let len = self.meta.len as usize;
            let aligned_len = len.next_multiple_of(ALIGN_SIZE.into());
            let buf = &mut vec[..aligned_len];

            // First, perform a dry run read to check for unwritten extents
            let has_unwritten_extents = self.read_from_block_devices(chunk_id, buf, true)?;

            if !has_unwritten_extents && !force_verify {
                // No unwritten extents and no forced verification; data is reliable
                return Ok(());
            }

            // Read from underlying block device to recover data that wasn't flushed to extents
            self.read_from_block_devices(chunk_id, buf, false)?;

            let checksum = crc_fast::crc32_iscsi(&buf[..len]);
            if checksum != self.meta.checksum {
                return Err(Error::ChecksumMismatch(format!(
                    "chunk {} checksum mismatch: expected {:08X}, actual {:08X}",
                    hex::encode_upper(chunk_id),
                    self.meta.checksum,
                    checksum
                )));
            }

            if has_unwritten_extents {
                // Persist recovered data back to file to prevent future recovery attempts
                tracing::info!("chunk {} re-write", hex::encode_upper(chunk_id));
                self.pwrite(&buf[..aligned_len], 0, false)?;
            }

            Ok(())
        })
    }
    fn read_from_block_devices(
        &self,
        chunk_id: &[u8],
        buf: &mut [u8],
        dry_run: bool,
    ) -> Result<bool> {
        self.check_io_range(0, buf.len())?;
        let mut remaining = buf;
        let mut unwritten = false;
        for (pos, allocator) in self.blocks() {
            if remaining.is_empty() {
                break;
            }
            let len = remaining.len().min(pos.chunk_size().0 as usize);
            let (part, rest) = remaining.split_at_mut(len);
            let state = allocator
                .clusters
                .read_from_block_device(chunk_id, pos, part, dry_run)?;
            unwritten |= !state.used_fallback;
            remaining = rest;
        }
        Ok(unwritten)
    }
}

impl Clone for Chunk {
    fn clone(&self) -> Self {
        let mut chunk = self
            .allocator
            .reference_first(self.owner, self.meta.clone(), ReferenceKind::Shared)
            .expect("live chunk must retain ownership of its position");
        for block in &self.additional_blocks {
            chunk
                .add_referenced_block(block.pos, block.allocator.clone(), ReferenceKind::Shared)
                .expect("live chunk must retain ownership of every block");
        }
        chunk
    }
}

impl Drop for Chunk {
    fn drop(&mut self) {
        self.allocator.dereference(self.meta.pos, self.owner);
    }
}

impl std::fmt::Debug for Chunk {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        std::fmt::Debug::fmt(&self.meta, f)
    }
}
