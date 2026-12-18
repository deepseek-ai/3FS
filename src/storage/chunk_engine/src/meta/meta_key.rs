use super::super::{Bytes, Error, GroupId, Position, Result};
use byteorder::{BigEndian, ByteOrder};

pub struct MetaKey(Bytes);

impl MetaKey {
    pub const CHUNK_META_KEY_PREFIX: u8 = 1;
    pub const GROUP_BITS_KEY_PERFIX: u8 = 2;
    pub const POS_TO_CHUNK_KEY_PREFIX: u8 = 3;
    pub const USED_SIZE_KEY_PREFIX: u8 = 4;
    pub const USED_SIZE_PREFIX_LEN_KEY: u8 = 5;
    pub const TIMESTAMP_KEY_PREFIX: u8 = 6;
    // pub const WRITING_CHUNK_KEY_PREFIX: u8 = 7;
    pub const VERSION_KEY: u8 = 8;
    pub const WRITING_CHUNK_KEY_PREFIX: u8 = 9;
    pub const BACKFILL_KEY_PREFIX: u8 = 10;
    pub const DIRTY_CHUNK_KEY_PREFIX: u8 = 11;
    pub const ACCESS_TIMESTAMP_KEY_PREFIX: u8 = 12;
    pub const DIRTY_CHUNK_EPOCH_KEY_PREFIX: u8 = 20;
    pub const TEST_KEY_PREFIX: u8 = b'm';

    fn prefix(mark: u8) -> Self {
        let mut vec = Bytes::new();
        vec.push(mark);
        Self(vec)
    }

    pub fn chunk_meta_key_prefix() -> Self {
        Self::prefix(Self::CHUNK_META_KEY_PREFIX)
    }

    /// Encode the ID without a metadata-family prefix. Namespace bytes always
    /// retain their legacy complemented representation. A marker >= 0x80 is
    /// shifted into the lower half of the key space and its suffix stays in
    /// ascending byte order; lower markers retain the complete V3 encoding.
    /// Short namespace prefixes have no marker and are complemented throughout.
    pub(crate) fn encoded_chunk_id(
        chunk_id: &[u8],
        prefix_len: usize,
    ) -> impl Iterator<Item = u8> + '_ {
        let ordered = chunk_id.get(prefix_len).is_some_and(|byte| *byte >= 0x80);
        chunk_id.iter().enumerate().map(move |(index, byte)| {
            if !ordered || index < prefix_len {
                !byte
            } else if index == prefix_len {
                byte - 0x80
            } else {
                *byte
            }
        })
    }

    pub fn chunk_meta_key(chunk_id: &[u8], prefix_len: usize) -> Self {
        let mut out = Self::chunk_meta_key_prefix();
        out.0.extend(Self::encoded_chunk_id(chunk_id, prefix_len));
        out
    }

    pub fn parse_chunk_meta_key(key: &[u8], prefix_len: usize) -> Bytes {
        let encoded = &key[1..];
        let ordered = encoded.get(prefix_len).is_some_and(|byte| *byte < 0x80);
        encoded
            .iter()
            .enumerate()
            .map(|(index, byte)| {
                if !ordered || index < prefix_len {
                    !byte
                } else if index == prefix_len {
                    byte + 0x80
                } else {
                    *byte
                }
            })
            .collect()
    }

    /// The original all-complemented representation, for V3 format inspection
    /// and migration only. Normal engine lookups must use `chunk_meta_key`.
    pub fn v3_chunk_meta_key(chunk_id: &[u8]) -> Self {
        let mut out = Self::chunk_meta_key_prefix();
        for byte in chunk_id {
            out.0.push(!byte);
        }
        out
    }

    pub fn parse_v3_chunk_meta_key(key: &[u8]) -> Bytes {
        let mut out = Bytes::new();
        for num in &key[1..] {
            out.push(!num);
        }
        out
    }

    pub fn group_bits_key_prefix() -> Self {
        Self::prefix(Self::GROUP_BITS_KEY_PERFIX)
    }

    pub fn group_bits_chunk_size_prefix(group_id: GroupId) -> Self {
        let mut out = Self::group_bits_key_prefix();
        out.0.extend_from_slice(&group_id.to_be_bytes()[..4]);
        out
    }

    pub fn group_bits_key(group_id: GroupId) -> Self {
        let mut out = Self::group_bits_key_prefix();
        out.0.extend_from_slice(&group_id.to_be_bytes());
        out
    }

    pub fn parse_group_bits_key(key: &[u8]) -> Result<GroupId> {
        if key.len() == std::mem::size_of::<u8>() + std::mem::size_of::<u64>() {
            let group_id = BigEndian::read_u64(&key[1..]);
            Ok(GroupId::from(group_id))
        } else {
            Err(Error::MetaError(format!(
                "parse group bits key fail: {key:?}"
            )))
        }
    }

    pub fn pos_to_chunk_key_prefix() -> Self {
        Self::prefix(Self::POS_TO_CHUNK_KEY_PREFIX)
    }

    pub fn group_to_chunks_key_prefix(group_id: GroupId) -> Self {
        let mut out = Self::pos_to_chunk_key_prefix();
        out.0
            .extend_from_slice(&Position::new(group_id, 0).to_be_bytes());
        out.0.pop();
        out
    }

    pub fn pos_to_chunk_key(pos: Position) -> Self {
        let mut out = Self::pos_to_chunk_key_prefix();
        out.0.extend_from_slice(&pos.to_be_bytes());
        out
    }

    pub fn parse_pos_to_chunk_key(key: &[u8]) -> Result<Position> {
        if key.len() == std::mem::size_of::<u8>() + std::mem::size_of::<u64>() {
            Ok(Position::from(BigEndian::read_u64(&key[1..])))
        } else {
            Err(Error::MetaError(format!(
                "parse pos to chunk key fail: {key:?}"
            )))
        }
    }

    pub fn used_size_key_prefix() -> Self {
        Self::prefix(Self::USED_SIZE_KEY_PREFIX)
    }

    pub fn used_size_key(prefix: &[u8]) -> Self {
        let mut out = Self::used_size_key_prefix();
        out.0.extend_from_slice(prefix);
        out
    }

    pub fn used_size_prefix_len_key() -> Self {
        Self::prefix(Self::USED_SIZE_PREFIX_LEN_KEY)
    }

    pub fn timestamp_key_prefix() -> Self {
        Self::prefix(Self::TIMESTAMP_KEY_PREFIX)
    }

    pub fn timestamp_key_filter(prefix: &[u8], timestamp: u64) -> Self {
        let mut out = Self::timestamp_key_prefix();
        out.0.extend_from_slice(prefix);
        out.0.extend_from_slice(&timestamp.to_be_bytes());
        out
    }

    pub fn timestamp_key_extend_last_chunk_id(
        &mut self,
        last_chunk_id: Option<&[u8]>,
        prefix_len: usize,
    ) {
        if let Some(chunk_id) = last_chunk_id {
            self.0.extend_from_slice(&chunk_id[prefix_len..]);
            self.0.push(0);
        }
    }

    pub fn timestamp_key(timestamp: u64, chunk_id: &[u8], prefix_len: usize) -> Self {
        let mut out = Self::timestamp_key_filter(&chunk_id[..prefix_len], timestamp);
        out.0.extend_from_slice(&chunk_id[prefix_len..]);
        out
    }

    pub fn parse_timestamp_key(key: &[u8], prefix_len: usize) -> Result<(u64, Bytes)> {
        const L: usize = std::mem::size_of::<u8>() + std::mem::size_of::<u64>();
        if key.len() > L + prefix_len {
            let mut chunk_id = Bytes::from(&key[1..1 + prefix_len]);
            let timestamp = BigEndian::read_u64(&key[1 + prefix_len..]);
            chunk_id.extend_from_slice(&key[L + prefix_len..]);
            Ok((timestamp, chunk_id))
        } else {
            Err(Error::MetaError(format!(
                "parse timestamp key fail: {key:?}"
            )))
        }
    }

    pub fn version_key() -> Self {
        Self::prefix(Self::VERSION_KEY)
    }

    pub fn writing_chunk_key_prefix() -> Self {
        Self::prefix(Self::WRITING_CHUNK_KEY_PREFIX)
    }

    pub fn writing_chunk_key(chunk_id: &[u8]) -> Self {
        let mut out = Self::writing_chunk_key_prefix();
        out.0.extend_from_slice(chunk_id);
        out
    }

    pub fn parse_writing_chunk_key(key: &[u8]) -> Result<Bytes> {
        if key.len() > 1 {
            Ok(Bytes::from(&key[1..]))
        } else {
            Err(Error::MetaError(format!(
                "parse writing chunk key fail: {key:?}"
            )))
        }
    }

    pub fn backfill_key_prefix() -> Self {
        Self::prefix(Self::BACKFILL_KEY_PREFIX)
    }

    pub fn backfill_key(chunk_id: &[u8]) -> Self {
        let mut out = Self::backfill_key_prefix();
        out.0.extend_from_slice(chunk_id);
        out
    }

    /// Legacy dirty markers, read and cleared but no longer written by Engine.
    pub fn dirty_chunk_key_prefix() -> Self {
        Self::prefix(Self::DIRTY_CHUNK_KEY_PREFIX)
    }

    pub fn dirty_chunk_key(chunk_id: &[u8]) -> Self {
        let mut out = Self::dirty_chunk_key_prefix();
        out.0.extend_from_slice(chunk_id);
        out
    }

    pub fn parse_dirty_chunk_key(key: &[u8]) -> Result<Bytes> {
        if key.first() == Some(&Self::DIRTY_CHUNK_KEY_PREFIX) && key.len() > 1 {
            Ok(Bytes::from(&key[1..]))
        } else {
            Err(Error::MetaError(format!(
                "parse dirty chunk key fail: {key:?}"
            )))
        }
    }

    pub fn dirty_chunk_epoch_key_prefix() -> Self {
        Self::prefix(Self::DIRTY_CHUNK_EPOCH_KEY_PREFIX)
    }

    /// Epoch comes first so a cleanup can stop before newer epochs.
    /// A separate prefix keeps arbitrary legacy chunk IDs unambiguous.
    pub fn dirty_chunk_epoch_key(epoch: u64, chunk_id: &[u8]) -> Self {
        let mut out = Self::dirty_chunk_epoch_key_prefix();
        out.0.extend_from_slice(&epoch.to_be_bytes());
        out.0.extend_from_slice(chunk_id);
        out
    }

    pub fn parse_dirty_chunk_epoch_key(key: &[u8]) -> Result<(u64, Bytes)> {
        if key.first() != Some(&Self::DIRTY_CHUNK_EPOCH_KEY_PREFIX) || key.len() <= 9 {
            return Err(Error::MetaError(format!(
                "parse dirty chunk epoch key fail: {key:?}"
            )));
        }
        Ok((BigEndian::read_u64(&key[1..9]), Bytes::from(&key[9..])))
    }

    /// Uses the same marker-dependent encoding as `chunk_meta_key` so that keys
    /// under ACCESS_TIMESTAMP_KEY_PREFIX share the same ordering as
    /// CHUNK_META_KEY_PREFIX, enabling efficient two-pointer traversal.
    pub fn access_timestamp_key_prefix() -> Self {
        Self::prefix(Self::ACCESS_TIMESTAMP_KEY_PREFIX)
    }

    pub fn access_timestamp_key(chunk_id: &[u8], prefix_len: usize) -> Self {
        let mut out = Self::chunk_meta_key(chunk_id, prefix_len);
        out.0[0] = Self::ACCESS_TIMESTAMP_KEY_PREFIX;
        out
    }
}

impl AsRef<[u8]> for MetaKey {
    fn as_ref(&self) -> &[u8] {
        &self.0
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn marker_encoding_is_bijective_and_preserves_both_regions() {
        use super::MetaKey;
        use std::collections::BTreeSet;

        let suffixes: &[&[u8]] = &[
            &[],
            &[0],
            &[0, 0],
            &[0, 0xff],
            &[0x7f],
            &[0x80],
            &[0xff],
            &[0xff, 0],
            &[0xff, 0xff],
            &[0; 64],
            &[0xff; 64],
        ];
        for prefix in [b"".as_slice(), &[0xff], &[0x80, 0, 0xff]] {
            let mut encoded_ids = BTreeSet::new();
            let mut ordered = Vec::new();
            for marker in 0..=u8::MAX {
                for suffix in suffixes {
                    let id = [prefix, &[marker], *suffix].concat();
                    let key = MetaKey::chunk_meta_key(&id, prefix.len());
                    let access_key = MetaKey::access_timestamp_key(&id, prefix.len());
                    assert_eq!(
                        MetaKey::parse_chunk_meta_key(key.as_ref(), prefix.len()).as_ref(),
                        id
                    );
                    assert_eq!(
                        MetaKey::parse_chunk_meta_key(access_key.as_ref(), prefix.len()).as_ref(),
                        id
                    );
                    assert_eq!(&key.as_ref()[1..], &access_key.as_ref()[1..]);
                    assert!(
                        encoded_ids.insert(key.as_ref().to_vec()),
                        "collision for {id:?}"
                    );
                    let expected_marker = if marker < 0x80 {
                        !marker
                    } else {
                        marker - 0x80
                    };
                    assert_eq!(key.as_ref()[prefix.len() + 1], expected_marker);
                    if marker < 0x80 {
                        assert_eq!(key.as_ref(), MetaKey::v3_chunk_meta_key(&id).as_ref());
                    } else {
                        assert_eq!(&key.as_ref()[prefix.len() + 2..], *suffix);
                        ordered.push((id, key.as_ref().to_vec()));
                    }
                }
            }
            // An independent original-ID sort must equal stored-key order across
            // every new marker, including prefix-related IDs and binary suffixes.
            ordered.sort_by(|left, right| left.0.cmp(&right.0));
            assert!(ordered.windows(2).all(|pair| pair[0].1 < pair[1].1));
            let lowest_legacy = MetaKey::chunk_meta_key(&[prefix, &[0x7f]].concat(), prefix.len());
            assert!(ordered
                .iter()
                .all(|(_, key)| key.as_slice() < lowest_legacy.as_ref()));
        }
    }

    #[test]
    fn short_namespace_prefixes_do_not_select_an_encoding_mode() {
        use super::MetaKey;

        let id = [0xff, 0x80, 0, 0x7f];
        for prefix_len in 0..=id.len() {
            for length in 0..=prefix_len {
                let prefix = &id[..length];
                let key = MetaKey::chunk_meta_key(prefix, prefix_len);
                assert_eq!(key.as_ref(), MetaKey::v3_chunk_meta_key(prefix).as_ref());
                assert_eq!(
                    MetaKey::parse_chunk_meta_key(key.as_ref(), prefix_len).as_ref(),
                    prefix
                );
            }
        }
        assert_eq!(
            MetaKey::chunk_meta_key(&[0xff, 0x80, 0x80, 0, 0xff], 2).as_ref(),
            &[MetaKey::CHUNK_META_KEY_PREFIX, 0, 0x7f, 0, 0, 0xff]
        );
    }

    #[test]
    fn test_meta_key_create() {
        use super::super::super::*;

        let prefix = MetaKey::chunk_meta_key_prefix();
        assert_eq!(prefix.as_ref(), [MetaKey::CHUNK_META_KEY_PREFIX]);

        let meta_key = MetaKey::chunk_meta_key(&[1, 2, 3, 4], 0);
        assert_eq!(
            meta_key.as_ref(),
            [MetaKey::CHUNK_META_KEY_PREFIX, !1, !2, !3, !4]
        );

        let group_id = GroupId::new(CHUNK_SIZE_NORMAL, 1, 2);
        let pos = Position::new(group_id, 3);
        let pos_to_chunk_key = MetaKey::pos_to_chunk_key(pos);
        assert_eq!(pos_to_chunk_key.as_ref().len(), 1 + 8);
        let parsed_pos = MetaKey::parse_pos_to_chunk_key(pos_to_chunk_key.as_ref()).unwrap();
        assert_eq!(pos, parsed_pos);

        let group_to_chunks_key_prefix = MetaKey::group_to_chunks_key_prefix(group_id);
        assert_eq!(group_to_chunks_key_prefix.as_ref().len(), 8);

        assert!(MetaKey::parse_group_bits_key(&[]).is_err());
        assert!(MetaKey::parse_pos_to_chunk_key(&[]).is_err());

        let timestamp_key = MetaKey::timestamp_key(1024, &[1, 2, 3, 4], 2);
        let (timestamp, chunk) = MetaKey::parse_timestamp_key(&timestamp_key.0, 2).unwrap();
        assert_eq!(timestamp, 1024);
        assert_eq!(chunk, [1, 2, 3, 4].as_slice());

        MetaKey::parse_timestamp_key(&[MetaKey::TIMESTAMP_KEY_PREFIX, 0, 1, 2, 3, 4, 5, 6, 7], 0)
            .unwrap_err();

        MetaKey::parse_writing_chunk_key(MetaKey::writing_chunk_key_prefix().as_ref()).unwrap_err();

        // Test dirty chunk key functions
        let dirty_key = MetaKey::dirty_chunk_key(&[1, 2, 3, 4]);
        assert_eq!(
            dirty_key.as_ref(),
            [MetaKey::DIRTY_CHUNK_KEY_PREFIX, 1, 2, 3, 4]
        );
        let parsed_dirty = MetaKey::parse_dirty_chunk_key(dirty_key.as_ref()).unwrap();
        assert_eq!(parsed_dirty.as_slice(), &[1, 2, 3, 4]);

        MetaKey::parse_dirty_chunk_key(MetaKey::dirty_chunk_key_prefix().as_ref()).unwrap_err();
    }
}
