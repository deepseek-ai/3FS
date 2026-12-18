use chunk_engine::InlineVec;
use std::iter::FusedIterator;
use thin_vec::ThinVec;

fn assert_mixed_owning_iterator<I>(mut actual: I, values: &[u32])
where
    I: DoubleEndedIterator<Item = u32> + ExactSizeIterator + FusedIterator,
{
    let mut expected = values.iter().copied();
    while expected.len() > 0 {
        assert_eq!(actual.len(), expected.len());
        assert_eq!(actual.size_hint(), (expected.len(), Some(expected.len())));
        assert_eq!(actual.next(), expected.next());
        assert_eq!(actual.len(), expected.len());
        assert_eq!(actual.next_back(), expected.next_back());
    }
    assert_eq!(actual.len(), 0);
    assert_eq!(actual.size_hint(), (0, Some(0)));
    for _ in 0..3 {
        assert_eq!(actual.next(), None);
        assert_eq!(actual.next_back(), None);
    }
}

macro_rules! container_boundaries {
    ($name:ident, $capacity:expr, $heap:ty) => {
        #[test]
        fn $name() {
            const CAPACITY: usize = $capacity;
            type Values = InlineVec<u32, CAPACITY, $heap>;

            let empty = Values::new();
            assert!(empty.is_empty());
            assert_eq!(empty.capacity(), CAPACITY);
            assert_eq!(Values::default(), empty);
            let empty_with_spare_capacity = Values::from(Vec::with_capacity(1024));
            assert!(empty_with_spare_capacity.is_empty());
            assert_eq!(empty_with_spare_capacity.capacity(), CAPACITY);

            let mut lengths = vec![
                0,
                1,
                CAPACITY.saturating_sub(1),
                CAPACITY,
                CAPACITY + 1,
                CAPACITY + 2,
                1024,
            ];
            lengths.sort_unstable();
            lengths.dedup();
            for len in lengths {
                let expected: Vec<u32> = (0..len)
                    .map(|index| (index as u32).wrapping_mul(0x9e37_79b9))
                    .collect();
                let mut values = Values::from(expected.as_slice());
                assert_eq!(values.as_slice(), expected);
                assert!(values.capacity() >= len);
                if len <= CAPACITY {
                    assert_eq!(values.capacity(), CAPACITY);
                }

                let from_vec = Values::from(expected.clone());
                let collected: Values = expected.iter().copied().collect();
                assert_eq!(from_vec, values);
                assert_eq!(collected, values);
                assert_eq!((&values).into_iter().copied().collect::<Vec<_>>(), expected);
                assert_mixed_owning_iterator(from_vec.into_iter(), &expected);
                assert_mixed_owning_iterator(collected.into_iter(), &expected);

                let cloned = values.clone();
                if len > 0 {
                    values[0] ^= u32::MAX;
                    assert_ne!(values[0], cloned[0]);
                    assert_eq!(cloned.as_slice(), expected);
                }
                assert_mixed_owning_iterator(cloned.into_iter(), &expected);

                let mut appended = Values::new();
                for &value in &expected {
                    appended.push(value);
                }
                assert_eq!(appended.as_slice(), expected);
                if len <= CAPACITY {
                    assert_eq!(appended.capacity(), CAPACITY);
                }
                values.clear();
                appended.clear();
                for cleared in [&mut values, &mut appended] {
                    assert!(cleared.is_empty());
                    assert_eq!(cleared.capacity(), CAPACITY);
                    cleared.push(u32::MAX);
                    assert_eq!(cleared.as_slice(), &[u32::MAX]);
                }
            }
        }
    };
}

container_boundaries!(empty_inline_capacity_with_boxed_storage, 0, Box<[u32]>);
container_boundaries!(maximum_inline_capacity_with_boxed_storage, 255, Box<[u32]>);
container_boundaries!(empty_inline_capacity_with_thin_storage, 0, ThinVec<u32>);
container_boundaries!(maximum_inline_capacity_with_thin_storage, 255, ThinVec<u32>);
