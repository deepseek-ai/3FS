use derse::{Deserialize, Deserializer, Serialize, Serializer, VarInt64};
use std::ops::{Deref, DerefMut};

/// Inline chunk bytes with a pointer-sized header and a bulk byte codec.
///
/// The transparent wrapper preserves ThinVec's niche: Option<InlineData> is
/// one word, and None and Some(empty) are distinct without allocating. The
/// wire format is identical to Vec<u8>: a count followed by raw bytes.
#[derive(Clone, Debug, Eq)]
#[repr(transparent)]
pub struct InlineData(thin_vec::ThinVec<u8>);

impl InlineData {
    pub fn new() -> Self {
        Self(thin_vec::ThinVec::new())
    }

    pub fn as_slice(&self) -> &[u8] {
        self.0.as_slice()
    }

    pub fn capacity(&self) -> usize {
        self.0.capacity()
    }

    pub fn push(&mut self, value: u8) {
        self.0.push(value);
    }

    /// Release the allocation as well as its contents.
    pub fn clear(&mut self) {
        *self = Self::new();
    }
}

impl Default for InlineData {
    fn default() -> Self {
        Self::new()
    }
}

impl Deref for InlineData {
    type Target = [u8];

    fn deref(&self) -> &Self::Target {
        self.as_slice()
    }
}

impl DerefMut for InlineData {
    fn deref_mut(&mut self) -> &mut Self::Target {
        self.0.as_mut_slice()
    }
}

impl AsRef<[u8]> for InlineData {
    fn as_ref(&self) -> &[u8] {
        self.as_slice()
    }
}

impl<T: AsRef<[u8]> + ?Sized> PartialEq<T> for InlineData {
    fn eq(&self, other: &T) -> bool {
        self.as_slice() == other.as_ref()
    }
}

impl From<&[u8]> for InlineData {
    fn from(value: &[u8]) -> Self {
        let mut bytes = thin_vec::ThinVec::with_capacity(value.len());
        bytes.extend_from_slice(value);
        Self(bytes)
    }
}

impl From<Vec<u8>> for InlineData {
    fn from(value: Vec<u8>) -> Self {
        // ThinVec needs its own allocation to accommodate the length/capacity
        // header. Copy just the used bytes, discarding any spare Vec capacity.
        Self::from(value.as_slice())
    }
}

impl FromIterator<u8> for InlineData {
    fn from_iter<I: IntoIterator<Item = u8>>(iter: I) -> Self {
        Self(iter.into_iter().collect())
    }
}

impl IntoIterator for InlineData {
    type Item = u8;
    type IntoIter = thin_vec::IntoIter<u8>;

    fn into_iter(self) -> Self::IntoIter {
        self.0.into_iter()
    }
}

impl<'a> IntoIterator for &'a InlineData {
    type Item = &'a u8;
    type IntoIter = std::slice::Iter<'a, u8>;

    fn into_iter(self) -> Self::IntoIter {
        self.iter()
    }
}

impl Serialize for InlineData {
    fn serialize_to<S: Serializer>(&self, serializer: &mut S) -> derse::Result<()> {
        // derse writes backwards. Preserve the sequence format without derived
        // struct framing or one serializer call per byte.
        serializer.prepend(self.as_slice())?;
        VarInt64(self.len() as u64).serialize_to(serializer)
    }
}

impl<'a> Deserialize<'a> for InlineData {
    fn deserialize_from<D: Deserializer<'a>>(buf: &mut D) -> derse::Result<Self> {
        let len = usize::try_from(VarInt64::deserialize_from(buf)?.0)
            .map_err(|_| derse::Error::InvalidValue("inline data length exceeds usize".into()))?;
        // Validate the entire payload before allocating. Slice decoding borrows
        // these bytes, then copies into one exact-size ThinVec allocation.
        let bytes = buf.pop(len)?;
        Ok(Self::from(bytes.as_ref()))
    }
}
