use chunk_engine::{AccessTimestamp, ChunkMeta, ETag, FragmentChecksums, InlineData, Position};
use derse::{Deserialize, Serialize};

// Freeze the old field types and order here: changing an in-memory container must
// preserve records already stored in RocksDB and records read by older binaries.
#[derive(derse::Serialize, derse::Deserialize, Clone, Debug, PartialEq, Eq)]
#[repr(C)]
struct LegacyChunkMeta {
    pos: Position,
    chain_ver: u32,
    chunk_ver: u32,
    len: u32,
    checksum: u32,
    timestamp: u64,
    last_request_id: u64,
    last_client_low: u64,
    last_client_high: u64,
    etag: tinyvec::TinyVec<[u8; 14]>,
    uncommitted: bool,
    inline_data: Option<Vec<u8>>,
    fragment_checksums: Vec<u32>,
    access_timestamp: AccessTimestamp,
    access_count: u32,
}

impl From<&LegacyChunkMeta> for ChunkMeta {
    fn from(meta: &LegacyChunkMeta) -> Self {
        Self {
            pos: meta.pos,
            chain_ver: meta.chain_ver,
            chunk_ver: meta.chunk_ver,
            len: meta.len,
            checksum: meta.checksum,
            timestamp: meta.timestamp,
            last_request_id: meta.last_request_id,
            last_client_low: meta.last_client_low,
            last_client_high: meta.last_client_high,
            etag: meta.etag.as_slice().into(),
            uncommitted: meta.uncommitted,
            inline_data: meta.inline_data.as_deref().map(Into::into),
            fragment_checksums: meta.fragment_checksums.as_slice().into(),
            access_timestamp: meta.access_timestamp,
            access_count: meta.access_count,
            additional_positions: Default::default(),
        }
    }
}

fn encode(value: &impl Serialize) -> Vec<u8> {
    value.serialize::<derse::DownwardBytes>().unwrap().to_vec()
}

// Append the frozen V7 Vec-backed trailing field to a legacy body. The in-memory
// container change must preserve its count-prefixed encoding and struct framing.
fn with_positions(legacy: &[u8], positions: &[Position]) -> Vec<u8> {
    let mut body = legacy;
    let old_len = derse::VarInt64::deserialize_from(&mut body).unwrap().0;
    assert_eq!(old_len as usize, body.len());
    let tail = encode(&positions.to_vec());
    let mut bytes = encode(&derse::VarInt64(old_len + tail.len() as u64));
    bytes.extend_from_slice(body);
    bytes.extend_from_slice(&tail);
    bytes
}

fn fixture_meta() -> LegacyChunkMeta {
    LegacyChunkMeta {
        pos: Position::from(0x0807_0605_0403_0201),
        chain_ver: 0x0c0b_0a09,
        chunk_ver: 0x100f_0e0d,
        len: 0x1413_1211,
        checksum: 0x1817_1615,
        timestamp: 0x201f_1e1d_1c1b_1a19,
        last_request_id: 0x2827_2625_2423_2221,
        last_client_low: 0x302f_2e2d_2c2b_2a29,
        last_client_high: 0x3837_3635_3433_3231,
        etag: b"etag1234".as_slice().into(),
        uncommitted: true,
        inline_data: None,
        fragment_checksums: vec![0, 0x1234_5678, u32::MAX],
        access_timestamp: AccessTimestamp::from_u64(0x4847_4645_4443_4241),
        access_count: 0x4c4b_4a49,
    }
}

fn fixture_bytes() -> Vec<u8> {
    // Literal legacy encoding, independent of either serializer implementation.
    hex::decode(concat!(
        "5c", // ChunkMeta payload length: 92 bytes.
        "0102030405060708090a0b0c0d0e0f10",
        "1112131415161718191a1b1c1d1e1f20",
        "2122232425262728292a2b2c2d2e2f30",
        "3132333435363738",
        "086574616731323334",         // ETag length and bytes.
        "01",                         // uncommitted.
        "00",                         // inline_data: None.
        "030000000078563412ffffffff", // Three checksums, including zero.
        "4142434445464748",           // access_timestamp.
        "494a4b4c",                   // access_count.
    ))
    .unwrap()
}

fn legacy_prefix(payload_len: usize) -> Vec<u8> {
    // All historical boundaries in this fixture fit a one-byte VarInt64.
    let mut bytes = fixture_bytes();
    bytes.truncate(payload_len + 1);
    bytes[0] = payload_len as u8;
    bytes
}

#[test]
fn inline_data_conversions_and_iterators_preserve_bytes() {
    for len in [0, 1, 127, 128, 4096] {
        let mut payload = Vec::with_capacity(len + 32);
        payload.extend((0..len).map(|i| (i * 255) as u8));
        let expected = payload.clone();
        let from_vec = InlineData::from(payload);
        let mut from_iter: InlineData = expected.iter().copied().collect();
        assert_eq!(from_vec.as_slice(), expected);
        assert_eq!(from_iter, from_vec);
        assert!((&from_vec).into_iter().eq(expected.iter()));
        assert!(from_vec.into_iter().eq(expected.iter().copied()));

        from_iter.clear();
        from_iter.push(255);
        from_iter.push(0);
        assert_eq!(from_iter.as_slice(), &[255, 0]);
    }
}

#[test]
fn compact_metadata_preserves_legacy_fields_and_reads_both_directions() {
    for etag_len in [0, 1, 8, 14, 15, 16, 17, 32, 127, 128] {
        let etag: Vec<u8> = (0..etag_len).map(|i| (i * 37) as u8).collect();
        for inline_len in [
            None,
            Some(0),
            Some(1),
            Some(5),
            Some(127),
            Some(128),
            Some(4096),
        ] {
            let inline =
                inline_len.map(|len| (0..len).map(|i| (i * 255) as u8).collect::<Vec<_>>());
            for checksum_count in [0, 1, 2, 3, 4, 127, 128, 1024] {
                for uncommitted in [false, true] {
                    let mut legacy = fixture_meta();
                    legacy.etag = etag.as_slice().into();
                    legacy.inline_data = inline.clone();
                    legacy.fragment_checksums = (0..checksum_count)
                        .map(|i| (i as u32).wrapping_mul(0x9e37_79b9))
                        .collect();
                    legacy.uncommitted = uncommitted;
                    let compact = ChunkMeta::from(&legacy);
                    let legacy_bytes = encode(&legacy);
                    let compact_bytes = encode(&compact);
                    assert_eq!(compact_bytes, with_positions(&legacy_bytes, &[]));
                    assert_eq!(
                        ChunkMeta::deserialize(legacy_bytes.as_slice()).unwrap(),
                        compact
                    );
                    assert_eq!(
                        LegacyChunkMeta::deserialize(compact_bytes.as_slice()).unwrap(),
                        legacy
                    );
                }
            }
        }
    }
}

#[test]
fn compact_metadata_reads_fixed_legacy_bytes() {
    let bytes = fixture_bytes();
    let legacy = fixture_meta();
    let compact = ChunkMeta::from(&legacy);
    assert_eq!(encode(&legacy), bytes);
    assert_eq!(encode(&compact), with_positions(&bytes, &[]));
    assert_eq!(
        LegacyChunkMeta::deserialize(bytes.as_slice()).unwrap(),
        legacy
    );
    assert_eq!(ChunkMeta::deserialize(bytes.as_slice()).unwrap(), compact);
}

#[test]
fn multi_extent_metadata_preserves_legacy_prefix_and_roundtrips_wal_framing() {
    let legacy = fixture_meta();
    let mut meta = ChunkMeta::from(&legacy);
    meta.additional_positions = vec![Position(123), Position(456)].into();
    let bytes = encode(&meta);
    assert_eq!(
        bytes,
        with_positions(&encode(&legacy), &meta.additional_positions)
    );
    assert_eq!(ChunkMeta::deserialize(bytes.as_slice()).unwrap(), meta);
    // The database-version gate is essential: an old schema can decode the
    // fixed prefix while silently dropping the new physical extents.
    assert_eq!(
        LegacyChunkMeta::deserialize(bytes.as_slice()).unwrap(),
        legacy
    );
    for is_remove in [false, true] {
        let mut wal = derse::DownwardBytes::default();
        // A following metadata record must remain outside the first record's body.
        let following = ChunkMeta::from(&legacy);
        following.serialize_to(&mut wal).unwrap();
        is_remove.serialize_to(&mut wal).unwrap();
        meta.serialize_to(&mut wal).unwrap();
        let mut input = wal.as_slice();
        assert_eq!(ChunkMeta::deserialize_from(&mut input).unwrap(), meta);
        assert_eq!(bool::deserialize_from(&mut input).unwrap(), is_remove);
        assert_eq!(ChunkMeta::deserialize_from(&mut input).unwrap(), following);
        assert!(input.is_empty());
    }
    for cut in 0..bytes.len() {
        assert!(ChunkMeta::deserialize(&bytes[..cut]).is_err());
    }
}

#[test]
fn extent_layout_validation_rejects_invalid_and_aliased_positions() {
    use chunk_engine::{GroupId, Size, CHUNK_SIZE_SMALL, CHUNK_SIZE_ULTRA};
    let first = Position::new(GroupId::new(CHUNK_SIZE_SMALL, 0, 0), 0);
    let second = Position::new(first.group_id(), 1);
    let mut meta = ChunkMeta {
        pos: first,
        len: 64 * 1024 + 1,
        additional_positions: vec![second].into(),
        ..Default::default()
    };
    meta.validate_positions().unwrap();
    assert_eq!(meta.positions().collect::<Vec<_>>(), vec![first, second]);
    assert_eq!(meta.capacity(), 128 * 1024);
    for invalid in [
        Position::null(),
        first,
        Position::new(GroupId::new(Size::kibibyte(33), 0, 0), 0),
    ] {
        meta.additional_positions = vec![invalid].into();
        assert!(meta.validate_positions().is_err());
    }
    meta.additional_positions = vec![second, second].into();
    assert!(meta.validate_positions().is_err());
    meta.additional_positions = vec![Position::new(GroupId::new(CHUNK_SIZE_ULTRA, 0, 0), 0)].into();
    assert!(meta.validate_positions().is_err());
    meta.additional_positions = vec![second].into();
    meta.pos = Position::null();
    assert!(meta.validate_positions().is_err());
    meta.pos = first;
    meta.len = 128 * 1024 + 1;
    assert!(meta.validate_positions().is_err());

    // The large-layout path also detects duplicates of the first and trailing positions.
    meta.additional_positions = (1..=32)
        .map(|index| Position::new(first.group_id(), index))
        .collect();
    meta.validate_positions().unwrap();
    for duplicate in [first, second] {
        meta.additional_positions[31] = duplicate;
        assert!(meta.validate_positions().is_err());
    }
}

#[test]
fn historical_records_default_only_missing_trailing_fields() {
    // Payload boundaries after ETag, uncommitted, inline_data, checksums,
    // access_timestamp and access_count, respectively.
    for payload_len in [65, 66, 67, 80, 88, 92] {
        let bytes = legacy_prefix(payload_len);
        let mut expected = fixture_meta();
        if payload_len < 66 {
            expected.uncommitted = false;
        }
        if payload_len < 80 {
            expected.fragment_checksums.clear();
        }
        if payload_len < 88 {
            expected.access_timestamp = AccessTimestamp::default();
        }
        if payload_len < 92 {
            expected.access_count = 0;
        }
        assert_eq!(
            LegacyChunkMeta::deserialize(bytes.as_slice()).unwrap(),
            expected
        );
        assert_eq!(
            ChunkMeta::deserialize(bytes.as_slice()).unwrap(),
            ChunkMeta::from(&expected)
        );
    }
}

#[test]
fn historical_metadata_preserves_wal_record_boundaries() {
    // Writing-chunk WAL entries serialize (ChunkMeta, is_remove). Missing
    // trailing metadata fields must not consume is_remove or the next record.
    let next_bytes = fixture_bytes();
    for payload_len in [65, 66, 67, 80, 88, 92] {
        let bytes = legacy_prefix(payload_len);
        let expected = ChunkMeta::deserialize(bytes.as_slice()).unwrap();
        for is_remove in [false, true] {
            let mut wal_bytes = bytes.clone();
            wal_bytes.push(u8::from(is_remove));
            wal_bytes.extend_from_slice(&next_bytes);
            let mut remaining = wal_bytes.as_slice();
            assert_eq!(
                ChunkMeta::deserialize_from(&mut remaining).unwrap(),
                expected
            );
            assert_eq!(bool::deserialize_from(&mut remaining).unwrap(), is_remove);
            assert_eq!(remaining, next_bytes);
            assert_eq!(
                ChunkMeta::deserialize_from(&mut remaining).unwrap(),
                ChunkMeta::from(&fixture_meta())
            );
            assert!(remaining.is_empty());
        }
    }

    let legacy = fixture_meta();
    let compact = ChunkMeta::from(&legacy);
    for is_remove in [false, true] {
        assert_eq!(
            <(LegacyChunkMeta, bool)>::deserialize(encode(&(&compact, is_remove)).as_slice())
                .unwrap(),
            (legacy.clone(), is_remove)
        );
        assert_eq!(
            <(ChunkMeta, bool)>::deserialize(encode(&(&legacy, is_remove)).as_slice()).unwrap(),
            (compact.clone(), is_remove)
        );
    }
}

#[test]
fn truncated_metadata_and_collection_lengths_are_rejected() {
    let bytes = fixture_bytes();
    // The outer length still promises a complete record.
    for cut in 0..bytes.len() {
        assert!(ChunkMeta::deserialize(&bytes[..cut]).is_err());
        assert!(LegacyChunkMeta::deserialize(&bytes[..cut]).is_err());
    }

    // A valid outer length cannot turn a partially present field into a default.
    for payload_len in [57, 58, 64, 68, 69, 79, 81, 87, 89, 91] {
        let bytes = legacy_prefix(payload_len);
        assert!(ChunkMeta::deserialize(bytes.as_slice()).is_err());
        assert!(LegacyChunkMeta::deserialize(bytes.as_slice()).is_err());
    }

    // Compare the replacement containers directly against their old field types
    // for incomplete VarInt64 lengths and insufficient element bytes.
    for malformed in [
        &[128][..],
        &[1][..],
        &[2, 255][..],
        &[17, 0, 0][..],
        &[129, 0, 0][..],
    ] {
        assert!(ETag::deserialize(malformed).is_err());
        assert!(tinyvec::TinyVec::<[u8; 14]>::deserialize(malformed).is_err());
    }
    let truncated_heap_etag = [&[17][..], &[42; 16][..]].concat();
    assert!(ETag::deserialize(truncated_heap_etag.as_slice()).is_err());
    assert!(tinyvec::TinyVec::<[u8; 14]>::deserialize(truncated_heap_etag.as_slice()).is_err());
    for malformed in [
        &[128][..],
        &[1][..],
        &[1, 0, 0, 0][..],
        &[2, 0, 0, 0, 0][..],
        &[3, 0, 0, 0, 0, 255, 255, 255, 255][..],
        &[4, 0, 0, 0, 0, 255, 255, 255, 255, 1, 2, 3, 4][..],
    ] {
        assert!(FragmentChecksums::deserialize(malformed).is_err());
        assert!(Vec::<u32>::deserialize(malformed).is_err());
    }
    // Counts that cannot fit a byte length must fail before reserving memory.
    for count in [(usize::MAX / 4) as u64 + 1, u64::MAX] {
        let bytes = encode(&derse::VarInt64(count));
        assert!(FragmentChecksums::deserialize(bytes.as_slice()).is_err());
    }
    for malformed in [&[1][..], &[1, 128][..], &[1, 1][..], &[1, 2, 255][..]] {
        assert!(Option::<InlineData>::deserialize(malformed).is_err());
        assert!(Option::<Vec<u8>>::deserialize(malformed).is_err());
    }
    for count in [127, 128, 4096, u64::MAX] {
        let mut bytes = encode(&derse::VarInt64(count));
        bytes.extend_from_slice(&[0, 255, 0]);
        assert!(InlineData::deserialize(bytes.as_slice()).is_err());
    }
}

#[test]
#[cfg(target_pointer_width = "64")]
fn compact_metadata_size_and_ffi_prefix_are_preserved() {
    use std::mem::{offset_of, size_of};

    assert_eq!(size_of::<LegacyChunkMeta>(), 152);
    assert_eq!(size_of::<ChunkMeta>(), 136);
    assert_eq!(size_of::<ETag>(), 24);
    assert_eq!(size_of::<InlineData>(), 8);
    assert_eq!(size_of::<Option<InlineData>>(), 8);
    assert_eq!(size_of::<FragmentChecksums>(), 16);

    // CXX borrows this repr(C) fixed-field prefix as RawMeta.
    assert_eq!(offset_of!(ChunkMeta, pos), 0);
    assert_eq!(offset_of!(ChunkMeta, chain_ver), 8);
    assert_eq!(offset_of!(ChunkMeta, chunk_ver), 12);
    assert_eq!(offset_of!(ChunkMeta, len), 16);
    assert_eq!(offset_of!(ChunkMeta, checksum), 20);
    assert_eq!(offset_of!(ChunkMeta, timestamp), 24);
    assert_eq!(offset_of!(ChunkMeta, last_request_id), 32);
    assert_eq!(offset_of!(ChunkMeta, last_client_low), 40);
    assert_eq!(offset_of!(ChunkMeta, last_client_high), 48);
    assert_eq!(offset_of!(ChunkMeta, etag), 56);
}
