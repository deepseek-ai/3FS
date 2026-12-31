use super::super::*;
use thin_vec::ThinVec;

#[derive(derse::Serialize, derse::Deserialize, Clone, PartialEq, Eq, Debug)]
#[repr(C)]
pub struct ChunkMeta {
    pub pos: Position,
    pub chain_ver: u32,
    pub chunk_ver: u32,
    pub len: u32,
    pub checksum: u32,
    pub timestamp: u64,
    pub last_request_id: u64,
    pub last_client_low: u64,
    pub last_client_high: u64,
    pub etag: ETag,
    pub uncommitted: bool,
    pub inline_data: Option<InlineData>,
    /// Fragment checksums for fine-grained read IO checksum verification.
    /// Each element is a CRC32C checksum for a 64 KiB fragment.
    pub fragment_checksums: FragmentChecksums,
    /// Combined access timestamp recording when this chunk was last read / checked.
    /// High 32 bits: `primary_ts` (seconds since epoch) — last read access.
    /// Low  32 bits: `secondary_ts` (seconds since epoch) — last check access.
    /// Used by external GC services with independent rules per field.
    /// Defaults to 0 for backward compatibility with old data.
    pub access_timestamp: AccessTimestamp,
    /// Number of times the access_timestamp's primary_ts has been updated.
    /// Incremented on each read access (update_primary_ts). Not incremented for
    /// secondary_ts-only updates. Capped at u32::MAX.
    /// Defaults to 0 for backward compatibility with old data.
    pub access_count: u32,
    /// Physical extents following `pos`, in logical byte order. Missing in legacy
    /// records, whose data occupies only `pos`. Each extent contributes its full
    /// capacity; only the final extent may extend beyond `len`.
    pub additional_positions: ThinVec<Position>,
}

impl ChunkMeta {
    pub(crate) const MAX_LINEAR_POSITION_SEARCH: usize = 16;

    pub fn now() -> u64 {
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_micros() as _
    }

    pub fn set_default_etag_if_need(&mut self) {
        if self.etag.is_empty() {
            self.etag = ETag::from(self.checksum.to_le_bytes().as_slice());
        }
    }

    /// Preserve the extent layout and capacity while omitting inline data and fragment checksums.
    pub(crate) fn for_metadata_page(&self) -> Self {
        Self {
            etag: self.etag.clone(),
            inline_data: None,
            fragment_checksums: Default::default(),
            additional_positions: self.additional_positions.clone(),
            ..*self
        }
    }

    pub fn is_inline(&self) -> bool {
        self.pos.is_null()
    }

    pub fn positions(&self) -> impl Iterator<Item = Position> + '_ {
        std::iter::once(self.pos)
            .chain(self.additional_positions.iter().copied())
            .filter(|pos| !pos.is_null())
    }

    pub fn contains_position(&self, pos: Position) -> bool {
        !pos.is_null() && (self.pos == pos || self.additional_positions.contains(&pos))
    }

    /// Preserve physical layout order while skipping positions shared with another version.
    pub(crate) fn positions_missing_from<'a>(
        &'a self,
        other: Option<&'a Self>,
    ) -> impl Iterator<Item = Position> + 'a {
        let indexed = other
            .filter(|other| {
                self.additional_positions.len() >= Self::MAX_LINEAR_POSITION_SEARCH
                    && other.additional_positions.len() >= Self::MAX_LINEAR_POSITION_SEARCH
            })
            .map(|other| other.positions().collect::<FastHashSet<_>>());
        self.positions().filter(move |pos| {
            !indexed.as_ref().map_or_else(
                || other.is_some_and(|other| other.contains_position(*pos)),
                |indexed| indexed.contains(pos),
            )
        })
    }

    /// Total physical capacity. Loaded layouts are validated before use.
    pub fn capacity(&self) -> u32 {
        self.positions().fold(0u32, |capacity, pos| {
            capacity.saturating_add(pos.chunk_size().0 as u32)
        })
    }

    pub fn validate_positions(&self) -> Result<()> {
        if self.is_inline() {
            if !self.additional_positions.is_empty() {
                return Err(Error::MetaError("inline chunk has disk extents".into()));
            }
            return Ok(());
        }
        let mut capacity = 0u64;
        let mut seen = (self.additional_positions.len() >= Self::MAX_LINEAR_POSITION_SEARCH)
            .then(FastHashSet::default);
        for (index, pos) in std::iter::once(self.pos)
            .chain(self.additional_positions.iter().copied())
            .enumerate()
        {
            let size = pos.chunk_size().0;
            if pos.is_null()
                || !(CHUNK_SIZE_EXACT_MIN.0..=CHUNK_SIZE_ULTRA.0).contains(&size)
                || size % CHUNK_SIZE_EXACT_ALIGN.0 != 0
                || seen.as_mut().map_or_else(
                    || {
                        index > 0
                            && (pos == self.pos
                                || self.additional_positions[..index - 1].contains(&pos))
                    },
                    |seen| !seen.insert(pos),
                )
            {
                return Err(Error::MetaError(format!(
                    "invalid chunk extent {index}: {pos:?}"
                )));
            }
            capacity += size;
            if capacity > CHUNK_SIZE_ULTRA.0 {
                return Err(Error::MetaError(
                    "chunk extent capacity exceeds maximum".into(),
                ));
            }
        }
        if u64::from(self.len) > capacity {
            return Err(Error::MetaError(format!(
                "chunk length {} exceeds extent capacity {capacity}",
                self.len
            )));
        }
        Ok(())
    }

    /// Refresh both overall checksum and fragment checksums from data.
    /// Each fragment is 64 KiB (FRAGMENT_SIZE bytes).
    pub fn update_checksums_for_rewrite(&mut self, data: &[u8]) {
        self.len = data.len() as u32;
        self.fragment_checksums.clear();

        if data.is_empty() {
            self.checksum = 0;
            return;
        }

        self.checksum = self.push_fragment_checksums(0, data);
    }

    /// Append the checksum of every fragment of `data`, which must start on a fragment
    /// boundary, and return the overall checksum extended from `checksum` by `data`.
    ///
    /// Full fragments are hashed once: their contribution to the overall checksum comes
    /// from a table lookup. Only a partial last fragment is hashed a second time.
    fn push_fragment_checksums(&mut self, mut checksum: u32, data: &[u8]) -> u32 {
        for fragment in data.chunks(FRAGMENT_SIZE) {
            let fragment_checksum = crc_fast::crc32_iscsi(fragment);
            self.fragment_checksums.push(fragment_checksum);
            checksum = if fragment.len() == FRAGMENT_SIZE {
                crc32c_combine_full_fragment(checksum, fragment_checksum)
            } else {
                crc32c_append(checksum, fragment)
            };
        }
        checksum
    }

    /// Incrementally update `len`, overall checksum, and fragment checksums when appending data.
    ///
    /// This should be called whenever bytes are appended to the end of the chunk data that
    /// `ChunkMeta` describes. It keeps `len`, the overall CRC32C checksum (`checksum`), and
    /// the per-fragment CRC32C checksums in `fragment_checksums` consistent with the on-disk
    /// data layout, where each fragment covers `FRAGMENT_SIZE` bytes.
    ///
    /// # Errors
    ///
    /// Returns `Error::InvalidArg` if `self.len > 0` but `self.fragment_checksums` is empty.
    /// This ensures that we don't accidentally lose fine-grained checksum tracking. Chunks
    /// without fragment checksums should be converted (e.g., via Copy-on-Write) before
    /// appending; this conversion is performed automatically by the Engine when appending
    /// data (see `Engine::update_chunk`).
    ///
    /// Normal operation:
    /// - The overall checksum is extended from the existing one. Full fragments are combined
    ///   by table lookup, so their data is hashed only once.
    /// - If there is a partially filled last fragment (i.e. `self.len % FRAGMENT_SIZE != 0`
    ///   before the append), the new data is first used to complete that fragment, updating
    ///   the last entry in `fragment_checksums`.
    /// - Remaining full fragments in `data` are then processed in `FRAGMENT_SIZE` chunks,
    ///   each producing a new entry in `fragment_checksums`.
    ///
    /// Invariants:
    /// - After a successful call, `fragment_checksums.len()` matches the number of full or
    ///   partial fragments implied by `len` and `FRAGMENT_SIZE`.
    pub fn update_for_append(&mut self, mut data: &[u8]) -> Result<()> {
        if self.len > 0 && self.fragment_checksums.is_empty() {
            return Err(Error::InvalidArg(
                "chunk has len > 0 but no fragment_checksums".to_string(),
            ));
        }

        let mut new_checksum = self.checksum;
        let last_fragment_len = self.len as usize % FRAGMENT_SIZE;
        self.len += data.len() as u32;
        if last_fragment_len > 0 {
            let fragment_len = std::cmp::min(FRAGMENT_SIZE - last_fragment_len, data.len());
            let last_fragment_crc32c = self
                .fragment_checksums
                .last_mut()
                .expect("fragment_checksums should not be empty");
            *last_fragment_crc32c = crc32c_append(*last_fragment_crc32c, &data[..fragment_len]);
            new_checksum = crc32c_append(new_checksum, &data[..fragment_len]);
            data = &data[fragment_len..];
        }

        self.checksum = self.push_fragment_checksums(new_checksum, data);
        Ok(())
    }
}

impl Default for ChunkMeta {
    fn default() -> Self {
        Self {
            pos: Position::new(GroupId::new(Size::GB, 0, 0), 0),
            chain_ver: 0,
            chunk_ver: 0,
            len: 0,
            checksum: 0,
            timestamp: Self::now(),
            last_request_id: 0,
            last_client_low: 0,
            last_client_high: 0,
            etag: Default::default(),
            uncommitted: false,
            inline_data: Default::default(),
            fragment_checksums: Default::default(),
            access_timestamp: AccessTimestamp::default(),
            access_count: 0,
            additional_positions: Default::default(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use derse::{Deserialize, Serialize};

    #[test]
    fn test_chunk_meta_seralization() {
        let mut ser = ChunkMeta {
            pos: Position::new(GroupId::default(), 88),
            chain_ver: 1,
            chunk_ver: 1,
            len: 2,
            timestamp: 0,
            etag: ETag::from(b"hello".as_slice()),
            ..Default::default()
        };

        let bytes: derse::DownwardBytes = ser.serialize().unwrap();
        assert_eq!(
            bytes.as_slice(),
            &[
                78, 88, 0, 0, 0, 0, 0, 8, 0, 1, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                0, 0, 5, b'h', b'e', b'l', b'l', b'o', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                0,
            ]
        );

        let der = ChunkMeta::deserialize(&bytes[..]).unwrap();
        assert_eq!(ser, der);

        ser.update_for_append(&[1, 2, 3, 4, 5]).unwrap_err();
    }

    #[test]
    fn test_chunk_meta_seralization_with_fragment_checksums() {
        let ser = ChunkMeta {
            pos: Position::new(GroupId::default(), 88),
            chain_ver: 1,
            chunk_ver: 1,
            len: 128 * 1024,
            timestamp: 0,
            etag: ETag::from(b"hello".as_slice()),
            fragment_checksums: vec![0x12345678, 0x9abcdef0].into(),
            ..Default::default()
        };

        let bytes: derse::DownwardBytes = ser.serialize().unwrap();
        let der = ChunkMeta::deserialize(&bytes[..]).unwrap();
        assert_eq!(ser, der);
        assert_eq!(der.fragment_checksums, vec![0x12345678, 0x9abcdef0]);
    }

    #[test]
    fn test_chunk_meta_backward_compatibility() {
        // Old serialized data without access_timestamp should deserialize with access_timestamp=0.
        let old_bytes: &[u8] = &[
            65, 88, 0, 0, 0, 0, 0, 8, 0, 1, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            5, b'h', b'e', b'l', b'l', b'o', 0, 0, 0,
        ];
        let meta = ChunkMeta::deserialize(old_bytes).unwrap();
        assert_eq!(meta.chain_ver, 1);
        assert_eq!(meta.chunk_ver, 1);
        assert_eq!(meta.len, 2);
        assert_eq!(meta.access_timestamp, AccessTimestamp::default());
        assert!(meta.fragment_checksums.is_empty());
    }

    #[test]
    fn test_chunk_meta_access_timestamp_roundtrip() {
        let ts = AccessTimestamp::new(100, 200);
        let ser = ChunkMeta {
            pos: Position::new(GroupId::default(), 42),
            chain_ver: 3,
            chunk_ver: 5,
            len: 1024,
            timestamp: 100,
            access_timestamp: ts,
            etag: ETag::from(b"tag".as_slice()),
            ..Default::default()
        };
        let bytes: derse::DownwardBytes = ser.serialize().unwrap();
        let der = ChunkMeta::deserialize(&bytes[..]).unwrap();
        assert_eq!(ser, der);
        assert_eq!(der.access_timestamp, ts);
        assert_eq!(der.access_timestamp.primary_ts(), 100);
        assert_eq!(der.access_timestamp.secondary_ts(), 200);
    }

    /// Overall and fragment checksums must equal direct hashes of the same bytes, whatever
    /// the sizes and alignments of the writes that produced them.
    #[test]
    fn test_checksums_match_direct_hash() {
        const F: usize = FRAGMENT_SIZE;
        let data: Vec<u8> = (0..4 * F + 4097)
            .map(|i| (i * 31 + i / 251) as u8)
            .collect();
        let check = |meta: &ChunkMeta, len: usize| {
            assert_eq!(meta.len as usize, len);
            assert_eq!(meta.checksum, crc32c::crc32c(&data[..len]), "len {len}");
            let expected: Vec<u32> = data[..len].chunks(F).map(crc32c::crc32c).collect();
            assert_eq!(meta.fragment_checksums.as_slice(), expected.as_slice());
        };
        let sizes = [0, 1, 4096, F - 1, F, F + 1, 2 * F, 3 * F + 777, data.len()];
        for first in sizes {
            let mut meta = ChunkMeta::default();
            meta.update_checksums_for_rewrite(&data[..first]);
            check(&meta, first);
            for end in sizes.into_iter().filter(|end| *end >= first) {
                let mut meta = meta.clone();
                meta.update_for_append(&data[first..end]).unwrap();
                check(&meta, end);
            }
        }
    }
}
