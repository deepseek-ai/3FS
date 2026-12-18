use std::ops::{Deref, DerefMut};
use thin_vec::ThinVec;

/// Heap storage used when an InlineVec exceeds its inline capacity.
///
/// Boxed slices keep an exact-size allocation, while ThinVec retains spare
/// capacity for amortized append growth. Neither policy changes the wire format.
pub trait InlineVecHeap<T>:
    Clone
    + DerefMut<Target = [T]>
    + From<Vec<T>>
    + for<'a> From<&'a [T]>
    + FromIterator<T>
    + IntoIterator<Item = T>
{
    fn capacity(&self) -> usize;
    fn push(&mut self, value: T);
}

impl<T: Copy> InlineVecHeap<T> for Box<[T]> {
    fn capacity(&self) -> usize {
        self.len()
    }

    fn push(&mut self, value: T) {
        let mut values = Vec::with_capacity(self.len() + 1);
        values.extend_from_slice(self);
        values.push(value);
        *self = values.into_boxed_slice();
    }
}

impl<T: Copy> InlineVecHeap<T> for ThinVec<T> {
    fn capacity(&self) -> usize {
        ThinVec::capacity(self)
    }

    fn push(&mut self, value: T) {
        ThinVec::push(self, value);
    }
}

/// A small vector with configurable inline capacity and heap storage.
///
/// Up to N elements are stored inline, without allocating to construct or clone.
/// N must be at most 255: a one-byte length preserves the compact enum layout.
/// Serialization is supplied by concrete aliases to preserve their wire formats
/// and specialized byte decoding.
#[derive(Clone)]
#[repr(transparent)]
pub struct InlineVec<T, const N: usize, H>(Storage<T, N, H>);

#[derive(Clone)]
enum Storage<T, const N: usize, H> {
    Inline { values: [T; N], len: u8 },
    Heap(H),
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> InlineVec<T, N, H> {
    const CAPACITY: usize = {
        assert!(N <= u8::MAX as usize, "inline capacity exceeds 255");
        N
    };

    pub fn new() -> Self {
        let _ = Self::CAPACITY;
        Self(Storage::Inline {
            values: [T::default(); N],
            len: 0,
        })
    }

    pub fn as_slice(&self) -> &[T] {
        match &self.0 {
            Storage::Inline { values, len } => &values[..*len as usize],
            Storage::Heap(values) => values,
        }
    }

    pub fn capacity(&self) -> usize {
        match &self.0 {
            Storage::Inline { .. } => Self::CAPACITY,
            Storage::Heap(values) => InlineVecHeap::capacity(values),
        }
    }

    /// Reset to an empty inline vector, releasing any heap allocation.
    pub fn clear(&mut self) {
        *self = Self::new();
    }

    /// Append using the chosen heap policy once inline capacity is exhausted.
    pub fn push(&mut self, value: T) {
        match &mut self.0 {
            Storage::Inline { values, len } if (*len as usize) < Self::CAPACITY => {
                values[*len as usize] = value;
                *len += 1;
            }
            Storage::Inline { values, .. } => {
                // The exact iterator length permits a single spill allocation.
                self.0 = Storage::Heap(values.iter().copied().chain(Some(value)).collect());
            }
            Storage::Heap(values) => InlineVecHeap::push(values, value),
        }
    }
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> Default for InlineVec<T, N, H> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> From<&[T]> for InlineVec<T, N, H> {
    fn from(value: &[T]) -> Self {
        if value.len() <= Self::CAPACITY {
            let mut values = [T::default(); N];
            values[..value.len()].copy_from_slice(value);
            Self(Storage::Inline {
                values,
                len: value.len() as u8,
            })
        } else {
            Self(Storage::Heap(value.into()))
        }
    }
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> From<Vec<T>> for InlineVec<T, N, H> {
    fn from(value: Vec<T>) -> Self {
        if value.len() <= Self::CAPACITY {
            Self::from(value.as_slice())
        } else {
            Self(Storage::Heap(value.into()))
        }
    }
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> FromIterator<T>
    for InlineVec<T, N, H>
{
    fn from_iter<I: IntoIterator<Item = T>>(iter: I) -> Self {
        let mut iter = iter.into_iter();
        let mut inline = Self::new();
        for _ in 0..Self::CAPACITY {
            match iter.next() {
                Some(value) => inline.push(value),
                None => return inline,
            }
        }
        match iter.next() {
            None => inline,
            Some(value) => Self(Storage::Heap(
                inline
                    .iter()
                    .copied()
                    .chain(Some(value))
                    .chain(iter)
                    .collect(),
            )),
        }
    }
}

impl<T, const N: usize, H: IntoIterator<Item = T>> IntoIterator for InlineVec<T, N, H> {
    type Item = T;
    type IntoIter = InlineVecIntoIter<T, N, H::IntoIter>;

    fn into_iter(self) -> Self::IntoIter {
        InlineVecIntoIter(match self.0 {
            Storage::Inline { values, len } => {
                IterStorage::Inline(values.into_iter().take(len as usize))
            }
            Storage::Heap(values) => IterStorage::Heap(IntoIterator::into_iter(values)),
        })
    }
}

/// An owning iterator that transfers either storage representation without allocating.
pub struct InlineVecIntoIter<T, const N: usize, I>(IterStorage<T, N, I>);

enum IterStorage<T, const N: usize, I> {
    Inline(std::iter::Take<std::array::IntoIter<T, N>>),
    Heap(I),
}

impl<T, const N: usize, I: Iterator<Item = T>> Iterator for InlineVecIntoIter<T, N, I> {
    type Item = T;

    fn next(&mut self) -> Option<Self::Item> {
        match &mut self.0 {
            IterStorage::Inline(iter) => iter.next(),
            IterStorage::Heap(iter) => iter.next(),
        }
    }

    fn size_hint(&self) -> (usize, Option<usize>) {
        match &self.0 {
            IterStorage::Inline(iter) => iter.size_hint(),
            IterStorage::Heap(iter) => iter.size_hint(),
        }
    }
}

impl<T, const N: usize, I: DoubleEndedIterator<Item = T>> DoubleEndedIterator
    for InlineVecIntoIter<T, N, I>
{
    fn next_back(&mut self) -> Option<Self::Item> {
        match &mut self.0 {
            IterStorage::Inline(iter) => iter.next_back(),
            IterStorage::Heap(iter) => iter.next_back(),
        }
    }
}

impl<T, const N: usize, I: ExactSizeIterator<Item = T>> ExactSizeIterator
    for InlineVecIntoIter<T, N, I>
{
}

impl<T, const N: usize, I: std::iter::FusedIterator<Item = T>> std::iter::FusedIterator
    for InlineVecIntoIter<T, N, I>
{
}

impl<'a, T: Copy + Default, const N: usize, H: InlineVecHeap<T>> IntoIterator
    for &'a InlineVec<T, N, H>
{
    type Item = &'a T;
    type IntoIter = std::slice::Iter<'a, T>;

    fn into_iter(self) -> Self::IntoIter {
        self.iter()
    }
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> Deref for InlineVec<T, N, H> {
    type Target = [T];

    fn deref(&self) -> &Self::Target {
        self.as_slice()
    }
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> DerefMut for InlineVec<T, N, H> {
    fn deref_mut(&mut self) -> &mut Self::Target {
        match &mut self.0 {
            Storage::Inline { values, len } => &mut values[..*len as usize],
            Storage::Heap(values) => values,
        }
    }
}

impl<T: Copy + Default, const N: usize, H: InlineVecHeap<T>> AsRef<[T]> for InlineVec<T, N, H> {
    fn as_ref(&self) -> &[T] {
        self.as_slice()
    }
}

impl<
        T: Copy + Default + PartialEq,
        const N: usize,
        H: InlineVecHeap<T>,
        U: AsRef<[T]> + ?Sized,
    > PartialEq<U> for InlineVec<T, N, H>
{
    fn eq(&self, other: &U) -> bool {
        self.as_slice() == other.as_ref()
    }
}

impl<T: Copy + Default + Eq, const N: usize, H: InlineVecHeap<T>> Eq for InlineVec<T, N, H> {}

impl<T: Copy + Default + std::fmt::Debug, const N: usize, H: InlineVecHeap<T>> std::fmt::Debug
    for InlineVec<T, N, H>
{
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        self.as_slice().fmt(f)
    }
}
