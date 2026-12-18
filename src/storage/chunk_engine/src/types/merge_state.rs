use super::super::*;
use derse::{Deserialize, Deserializer, Serialize, Serializer, VarInt64};

/// 256 bits cover every position index inside one group.
const WORDS: usize = 4;
/// Two varint counts (at most two bytes each) plus two 256-byte position sets.
const BODY_CAPACITY: usize = 520;

/// 256-bit acquire/release masks of the positions inside one group.
///
/// The on-disk encoding must stay identical to the historical
/// `HashSet<u8>` representation: a derse length-delimited struct body holding
/// the acquire set followed by the release set, each a varint count plus raw
/// position bytes. The bitmap is only an in-memory representation; the legacy
/// wire format is preserved byte for byte so old and new engines can read each
/// other's merge operands. Set counts and the body length use derse's
/// big-endian base-128 varints, reproduced exactly by `put_varint`. Trailing
/// fields may be omitted: derse's derived decoder defaults missing trailing
/// sets to empty, and this decoder mirrors that for historical operands.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct MergeState {
    pub acquire: [u64; WORDS],
    pub release: [u64; WORDS],
}

#[inline]
fn set_bit(bits: &mut [u64; WORDS], pos: u8) {
    bits[pos as usize >> 6] |= 1 << (pos & 63);
}

/// Encodes `value` as derse's big-endian base-128 varint, returning its length.
#[inline]
fn put_varint(out: &mut [u8], mut value: u64) -> usize {
    let mut groups = [0u8; 10];
    let mut len = 0;
    loop {
        groups[len] = (value & 0x7f) as u8;
        len += 1;
        value >>= 7;
        if value == 0 {
            break;
        }
    }
    for (index, group) in groups[..len].iter().rev().enumerate() {
        // Every byte but the last carries a continuation bit.
        out[index] = group | if index + 1 < len { 0x80 } else { 0 };
    }
    len
}

#[inline]
fn count_bits(bits: &[u64; WORDS]) -> u64 {
    bits.iter().map(|word| word.count_ones() as u64).sum()
}

impl MergeState {
    pub fn empty() -> Self {
        Self::default()
    }

    pub fn from(value: &[u8]) -> Result<Self> {
        Self::deserialize(value)
            .map_err(|e| Error::deserialize_err("MergeState", "MergeState::from", value, e))
    }

    pub fn acquire(pos: u8) -> Self {
        let mut bits = Self::empty();
        set_bit(&mut bits.acquire, pos);
        bits
    }

    pub fn release(pos: u8) -> Self {
        let mut bits = Self::empty();
        set_bit(&mut bits.release, pos);
        bits
    }

    /// Applies `right` after `self`: an acquire sets the bit and clears the
    /// release mark, a later release clears the bit and sets the release mark.
    /// Bitwise equivalent of the historical per-position HashSet loop.
    pub fn merge(&mut self, right: &Self) {
        for index in 0..WORDS {
            let acquire = right.acquire[index];
            self.acquire[index] |= acquire;
            self.release[index] &= !acquire;
            let release = right.release[index];
            self.release[index] |= release;
            self.acquire[index] &= !release;
        }
    }

    fn encode_set(bits: &[u64; WORDS], out: &mut [u8]) -> usize {
        let mut len = put_varint(out, count_bits(bits));
        for (index, word) in bits.iter().enumerate() {
            let mut pending = *word;
            while pending != 0 {
                let bit = pending.trailing_zeros() as usize;
                out[len] = (index * 64 + bit) as u8;
                len += 1;
                pending &= pending - 1;
            }
        }
        len
    }
}

impl Serialize for MergeState {
    fn serialize_to<S: Serializer>(&self, serializer: &mut S) -> derse::Result<()> {
        let mut body = [0u8; BODY_CAPACITY];
        let mut len = Self::encode_set(&self.acquire, &mut body);
        len += Self::encode_set(&self.release, &mut body[len..]);
        // The serializer prepends, so write the body before its length prefix.
        serializer.prepend(&body[..len])?;
        VarInt64(len as u64).serialize_to(serializer)
    }
}

impl<'a> Deserialize<'a> for MergeState {
    fn deserialize_from<D: Deserializer<'a>>(buf: &mut D) -> derse::Result<Self> {
        let VarInt64(body_len) = VarInt64::deserialize_from(buf)?;
        let mut body = buf.advance(body_len as usize)?;
        let mut state = Self::empty();
        for bits in [&mut state.acquire, &mut state.release] {
            // derse's derived struct decoder treats missing trailing fields as
            // default (empty) values, so truncated historical operands must
            // keep decoding instead of failing the whole merge.
            if body.is_empty() {
                break;
            }
            let VarInt64(count) = VarInt64::deserialize_from(&mut body)?;
            for &pos in body.pop(count as usize)?.as_ref() {
                set_bit(bits, pos);
            }
        }
        // Remaining body bytes are future trailing fields; the outer cursor has
        // already moved past the whole body, so they are skipped like derse does.
        Ok(state)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use derse::{Deserialize, DownwardBytes, Serialize, VarInt64};
    use std::collections::HashSet;

    /// Historical representation, kept only to verify byte-level compatibility.
    #[derive(Debug, PartialEq, derse::Deserialize, derse::Serialize)]
    struct LegacyMergeState {
        acquire: HashSet<u8>,
        release: HashSet<u8>,
    }

    /// A newer writer could append a trailing field; derse struct bodies are
    /// length-delimited so old readers must ignore it.
    #[derive(derse::Deserialize, derse::Serialize)]
    struct LegacyMergeStateWithExtra {
        acquire: HashSet<u8>,
        release: HashSet<u8>,
        extra: u8,
    }

    fn positions(bits: &[u64; WORDS]) -> HashSet<u8> {
        let mut out = HashSet::new();
        for (index, word) in bits.iter().enumerate() {
            let mut pending = *word;
            while pending != 0 {
                let bit = pending.trailing_zeros() as usize;
                out.insert((index * 64 + bit) as u8);
                pending &= pending - 1;
            }
        }
        out
    }

    #[test]
    fn wire_format_matches_legacy_single_bit() {
        // Golden bytes from the historical HashSet serialization.
        let empty = MergeState::empty().serialize::<DownwardBytes>().unwrap();
        assert_eq!(empty.as_slice(), &[2, 0, 0]);
        let acquire = MergeState::acquire(5).serialize::<DownwardBytes>().unwrap();
        assert_eq!(acquire.as_slice(), &[3, 1, 5, 0]);
        let release = MergeState::release(3).serialize::<DownwardBytes>().unwrap();
        assert_eq!(release.as_slice(), &[3, 0, 1, 3]);

        for pos in 0..=255u8 {
            for state in [MergeState::acquire(pos), MergeState::release(pos)] {
                let bytes = state.serialize::<DownwardBytes>().unwrap();
                let legacy: LegacyMergeState =
                    LegacyMergeState::deserialize(bytes.as_slice()).unwrap();
                assert_eq!(legacy.acquire, positions(&state.acquire));
                assert_eq!(legacy.release, positions(&state.release));
                assert_eq!(MergeState::from(bytes.as_slice()).unwrap(), state);
            }
        }
    }

    #[test]
    fn wire_format_matches_legacy_multi_bit() {
        let mut rng = 0x9e37_79b9_7f4a_7c15_u64;
        for _ in 0..500 {
            let mut state = MergeState::empty();
            for _ in 0..8 {
                rng ^= rng << 13;
                rng ^= rng >> 7;
                rng ^= rng << 17;
                let pos = (rng & 0xff) as u8;
                state.merge(&if rng & 0x100 == 0 {
                    MergeState::acquire(pos)
                } else {
                    MergeState::release(pos)
                });
            }
            let bytes = state.serialize::<DownwardBytes>().unwrap();
            let legacy: LegacyMergeState = LegacyMergeState::deserialize(bytes.as_slice()).unwrap();
            assert_eq!(legacy.acquire, positions(&state.acquire));
            assert_eq!(legacy.release, positions(&state.release));

            // Old writer -> new reader, including arbitrary HashSet order.
            let legacy = LegacyMergeState {
                acquire: positions(&state.acquire),
                release: positions(&state.release),
            };
            let bytes = legacy.serialize::<DownwardBytes>().unwrap();
            assert_eq!(MergeState::from(bytes.as_slice()).unwrap(), state);
        }
    }

    #[test]
    fn put_varint_matches_derse_varint64() {
        for value in [0u64, 1, 127, 128, 255, 256, 16_383, 16_384, u64::MAX] {
            let mut out = [0u8; 10];
            let len = put_varint(&mut out, value);
            let encoded = VarInt64(value).serialize::<DownwardBytes>().unwrap();
            assert_eq!(&out[..len], encoded.as_slice(), "varint {value}");
            let mut input = encoded.as_slice();
            assert_eq!(
                VarInt64::deserialize_from(&mut input).unwrap(),
                VarInt64(value)
            );
        }
    }

    /// A set with at least 128 positions makes the set count and the body
    /// length two-byte varints; that path must stay byte-compatible with the
    /// legacy encoder too.
    #[test]
    fn wire_format_matches_legacy_large_sets() {
        let mut state = MergeState::empty();
        for pos in 0..=199u8 {
            state.merge(&MergeState::acquire(pos));
        }
        state.merge(&MergeState::release(255));
        let bytes = state.serialize::<DownwardBytes>().unwrap();

        let mut header = bytes.as_slice();
        let VarInt64(body_len) = VarInt64::deserialize_from(&mut header).unwrap();
        assert_eq!(header.len(), body_len as usize);
        assert!(body_len >= 128);
        let VarInt64(acquire_count) = VarInt64::deserialize_from(&mut header).unwrap();
        assert_eq!(acquire_count, 200);
        assert!(acquire_count >= 128);

        let legacy: LegacyMergeState = LegacyMergeState::deserialize(bytes.as_slice()).unwrap();
        assert_eq!(legacy.acquire, positions(&state.acquire));
        assert_eq!(legacy.release, positions(&state.release));

        let legacy_bytes = legacy.serialize::<DownwardBytes>().unwrap();
        assert_eq!(MergeState::from(legacy_bytes.as_slice()).unwrap(), state);
    }

    #[test]
    fn trailing_body_fields_are_ignored() {
        let legacy = LegacyMergeStateWithExtra {
            acquire: HashSet::from([7, 250]),
            release: HashSet::from([9]),
            extra: 1,
        };
        let bytes = legacy.serialize::<DownwardBytes>().unwrap();
        let mut expected = MergeState::empty();
        expected.merge(&MergeState::acquire(7));
        expected.merge(&MergeState::acquire(250));
        expected.merge(&MergeState::release(9));
        assert_eq!(MergeState::from(bytes.as_slice()).unwrap(), expected);
    }

    #[test]
    fn malformed_operands_are_rejected() {
        assert!(MergeState::from(&[]).is_err());
        // Body length exceeds the input.
        assert!(MergeState::from(&[5, 0, 0]).is_err());
        // A set count exceeds the remaining body.
        assert!(MergeState::from(&[2, 5, 0]).is_err());
        // The declared body is shorter than the input body.
        assert!(MergeState::from(&[2, 1]).is_err());
    }

    /// derse's derived decoder accepts operands whose trailing sets were
    /// omitted (body length shorter than the full struct). The hand-written
    /// decoder must accept and decode exactly the same byte sequences.
    #[test]
    fn truncated_trailing_fields_match_legacy_decoder() {
        for bytes in [
            &[][..],
            &[0][..],
            &[1][..],
            &[1, 0][..],
            &[2, 1, 5][..],
            &[2, 0, 0][..],
            &[2, 1, 5, 0][..],
            &[3, 1, 5][..],
            &[3, 1, 5, 0][..],
            &[3, 1, 5, 0, 9][..],
            &[2, 0][..],
            &[2, 1][..],
            &[3, 1, 5, 1][..],
        ] {
            let legacy = LegacyMergeState::deserialize(bytes);
            let new = MergeState::from(bytes);
            match (legacy, new) {
                (Ok(legacy), Ok(new)) => {
                    assert_eq!(legacy.acquire, positions(&new.acquire), "{bytes:02x?}");
                    assert_eq!(legacy.release, positions(&new.release), "{bytes:02x?}");
                }
                (Err(_), Err(_)) => {}
                (legacy, new) => panic!("decoder mismatch for {bytes:02x?}: {legacy:?} vs {new:?}"),
            }
        }
    }

    #[test]
    fn test_merge_bits() {
        fn group_bits_apply(mut bits: GroupState, merge_bits: &MergeState) -> GroupState {
            bits.update(merge_bits);
            bits
        }

        let state = GroupState::empty();

        assert_eq!(group_bits_apply(state, &MergeState::empty()), state);

        let acquire_first_bit = MergeState::acquire(0);
        let state_after_acquire = group_bits_apply(state, &acquire_first_bit);
        assert_eq!(state_after_acquire.as_bytes()[0], 1);
        assert_eq!(state_after_acquire.as_bytes()[1..], state.as_bytes()[1..]);

        let release_first_bit = MergeState::release(0);
        let state_after_release = group_bits_apply(state_after_acquire, &release_first_bit);
        assert_eq!(state_after_release, state);

        let mut merge_bits = acquire_first_bit;
        merge_bits.merge(&release_first_bit);
        assert_eq!(merge_bits, release_first_bit);
        assert_eq!(state, group_bits_apply(state, &merge_bits));

        let mut merge_bits = MergeState::empty();
        for i in 0..=255 {
            merge_bits.merge(&MergeState::acquire(i));
        }
        let full_state = group_bits_apply(state, &merge_bits);
        assert!(full_state.is_full());

        for i in 0..=255 {
            merge_bits.merge(&MergeState::release(i));
        }
        let empty_state = group_bits_apply(full_state, &merge_bits);
        assert_eq!(empty_state, state);

        assert!(MergeState::from(&[]).is_err());
    }
}
