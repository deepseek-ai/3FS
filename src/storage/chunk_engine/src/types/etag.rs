use crate::{InlineVec, InlineVecIntoIter};
use derse::{Deserialize, Deserializer, Serialize, Serializer, VarInt64};
use std::borrow::Cow;

/// An arbitrary byte tag stored inline up to 16 bytes, or in an exact-size box.
///
/// This occupies 24 bytes on 64-bit targets. Constructing, cloning, or decoding
/// an inline tag from a byte slice does not allocate. The wire format is length
/// + raw bytes, identical to the previous representations.
pub type ETag = InlineVec<u8, 16, Box<[u8]>>;

/// An owning ETag iterator that transfers storage without allocating.
pub type ETagIntoIter = InlineVecIntoIter<u8, 16, std::vec::IntoIter<u8>>;

impl Serialize for ETag {
    fn serialize_to<S: Serializer>(&self, serializer: &mut S) -> derse::Result<()> {
        // Do not derive on either type: that would add enum/struct framing.
        serializer.prepend(self.as_slice())?;
        VarInt64(self.len() as u64).serialize_to(serializer)
    }
}

impl<'a> Deserialize<'a> for ETag {
    fn deserialize_from<D: Deserializer<'a>>(buf: &mut D) -> derse::Result<Self> {
        let len = usize::try_from(VarInt64::deserialize_from(buf)?.0)
            .map_err(|_| derse::Error::InvalidValue("ETag length exceeds usize".into()))?;
        // Validate the whole payload before allocating. The slice deserializer
        // borrows these bytes, so inline tags need no temporary heap buffer.
        Ok(match buf.pop(len)? {
            Cow::Borrowed(bytes) => Self::from(bytes),
            Cow::Owned(bytes) => Self::from(bytes),
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn iterators_preserve_bytes_on_both_sides_of_inline_capacity() {
        for len in [0, 1, 15, 16, 17, 32, 128] {
            let bytes: Vec<u8> = (0..len).map(|i| (i * 37) as u8).collect();
            let tag: ETag = bytes.iter().copied().collect();
            assert_eq!(tag.as_slice(), bytes);
            assert_eq!((&tag).into_iter().copied().collect::<Vec<_>>(), bytes);
            let mut iter = tag.clone().into_iter();
            assert_eq!(iter.len(), len);
            if len > 0 {
                assert_eq!(iter.next_back(), bytes.last().copied());
                assert_eq!(iter.len(), len - 1);
                assert_eq!(iter.collect::<Vec<_>>(), bytes[..len - 1]);
            }
            assert_eq!(tag.into_iter().collect::<Vec<_>>(), bytes);
        }
    }
}
