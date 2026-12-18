use crate::{InlineVec, InlineVecIntoIter};
use derse::{Deserialize, Deserializer, Serialize, Serializer, VarInt64};
use thin_vec::ThinVec;

/// Fragment CRC32C values stored inline for small chunks.
///
/// This occupies 16 bytes on 64-bit targets. Up to three checksums fit in the
/// same space as one, without allocating to construct, clone, or decode from a
/// byte slice. Larger lists use ThinVec to retain amortized append growth.
/// The wire format remains identical to Vec<u32>: count + little-endian values.
pub type FragmentChecksums = InlineVec<u32, 3, ThinVec<u32>>;

/// An owning FragmentChecksums iterator that transfers storage without allocating.
pub type FragmentChecksumsIntoIter = InlineVecIntoIter<u32, 3, thin_vec::IntoIter<u32>>;

impl Serialize for FragmentChecksums {
    fn serialize_to<S: Serializer>(&self, serializer: &mut S) -> derse::Result<()> {
        // derse writes backwards. Derived enum/struct framing would change
        // persisted metadata, so write exactly the original Vec<u32> encoding.
        for value in self.iter().rev() {
            value.serialize_to(serializer)?;
        }
        VarInt64(self.len() as u64).serialize_to(serializer)
    }
}

impl<'a> Deserialize<'a> for FragmentChecksums {
    fn deserialize_from<D: Deserializer<'a>>(buf: &mut D) -> derse::Result<Self> {
        let len = usize::try_from(VarInt64::deserialize_from(buf)?.0)
            .map_err(|_| derse::Error::InvalidValue("checksum count exceeds usize".into()))?;
        let byte_len = len
            .checked_mul(std::mem::size_of::<u32>())
            .ok_or_else(|| derse::Error::InvalidValue("checksum byte length overflows".into()))?;
        // Check the full payload before reserving space for an untrusted count.
        // Decode explicit little-endian values; persisted bytes may be unaligned.
        let bytes = buf.pop(byte_len)?;
        Ok(bytes
            .as_chunks::<{ std::mem::size_of::<u32>() }>()
            .0
            .iter()
            .map(|value| u32::from_le_bytes(*value))
            .collect())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn conversions_and_iterators_preserve_inline_and_heap_values() {
        for len in [0, 1, 2, 3, 4, 127, 128, 1024] {
            let values: Vec<u32> = (0..len)
                .map(|i| (i as u32).wrapping_mul(0x9e37_79b9))
                .collect();
            let checksums: FragmentChecksums = values.iter().copied().collect();
            assert_eq!(checksums, values);
            assert_eq!(FragmentChecksums::from(values.clone()), checksums);
            assert_eq!(FragmentChecksums::from(values.as_slice()), checksums);
            assert_eq!(
                (&checksums).into_iter().copied().collect::<Vec<_>>(),
                values
            );

            let mut iter = checksums.into_iter();
            let mut expected = values.into_iter();
            while !expected.as_slice().is_empty() {
                assert_eq!(iter.len(), expected.len());
                assert_eq!(iter.next(), expected.next());
                assert_eq!(iter.next_back(), expected.next_back());
            }
            assert_eq!(iter.size_hint(), (0, Some(0)));
            assert_eq!(iter.next(), None);
            assert_eq!(iter.next_back(), None);
        }
    }
}
