use chunk_engine::{ChunkMeta, ETag, FragmentChecksums, InlineData};
use derse::{Deserialize, Serialize};
use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;
use std::mem::size_of;
use thin_vec::ThinVec;

fn thin_vec_from_slice<T: Clone>(slice: &[T]) -> ThinVec<T> {
    let mut values = ThinVec::with_capacity(slice.len());
    values.extend_from_slice(slice);
    values
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct Allocations {
    allocations: usize,
    deallocations: usize,
    live_bytes: isize,
}

thread_local! {
    // Const initialization and a Copy value avoid allocating or installing a
    // destructor while the allocator is running. Other test threads are ignored.
    static TRACKING: Cell<Option<Allocations>> = const { Cell::new(None) };
}

struct TrackingAllocator;

#[global_allocator]
static ALLOCATOR: TrackingAllocator = TrackingAllocator;

fn record(update: impl FnOnce(&mut Allocations)) {
    let _ = TRACKING.try_with(|tracking| {
        if let Some(mut allocations) = tracking.get() {
            update(&mut allocations);
            tracking.set(Some(allocations));
        }
    });
}

unsafe impl GlobalAlloc for TrackingAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let ptr = unsafe { System.alloc(layout) };
        if !ptr.is_null() {
            record(|stats| {
                stats.allocations += 1;
                stats.live_bytes += layout.size() as isize;
            });
        }
        ptr
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        record(|stats| {
            stats.deallocations += 1;
            stats.live_bytes -= layout.size() as isize;
        });
        unsafe { System.dealloc(ptr, layout) };
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        let new_ptr = unsafe { System.realloc(ptr, layout, new_size) };
        if !new_ptr.is_null() {
            record(|stats| {
                stats.allocations += 1;
                stats.deallocations += 1;
                stats.live_bytes += new_size as isize - layout.size() as isize;
            });
        }
        new_ptr
    }
}

fn measure<T>(f: impl FnOnce() -> T) -> (T, Allocations) {
    struct StopTracking;
    impl Drop for StopTracking {
        fn drop(&mut self) {
            TRACKING.set(None);
        }
    }

    assert!(TRACKING.get().is_none());
    TRACKING.set(Some(Allocations::default()));
    let guard = StopTracking;
    let value = f();
    let allocations = TRACKING.get().unwrap();
    drop(guard);
    (value, allocations)
}

#[test]
fn empty_metadata_and_decoding_do_not_allocate() {
    assert_eq!(size_of::<ThinVec<u32>>(), size_of::<usize>());
    assert_eq!(size_of::<InlineData>(), size_of::<usize>());
    assert_eq!(size_of::<Option<InlineData>>(), size_of::<usize>());

    let (meta, allocations) = measure(|| ChunkMeta::default().clone());
    assert_eq!(allocations, Allocations::default());
    assert!(meta.etag.is_empty());
    assert!(meta.fragment_checksums.is_empty());
    assert!(meta.inline_data.is_none());

    let (inline_data, allocations) = measure(|| Some(InlineData::new()).clone());
    assert_eq!(allocations, Allocations::default());
    assert_eq!(inline_data.as_deref(), Some(&[][..]));

    for inline_data in [None, Some(InlineData::new())] {
        let original = ChunkMeta {
            inline_data,
            ..ChunkMeta::default()
        };
        let bytes = original.serialize::<derse::DownwardBytes>().unwrap();
        let (decoded, allocations) = measure(|| ChunkMeta::deserialize(bytes.as_ref()).unwrap());
        assert_eq!(allocations, Allocations::default());
        assert_eq!(decoded, original);
    }
}

#[test]
fn inline_data_uses_one_exact_allocation_and_owns_its_payload() {
    for len in [1, 5, 127, 128, 4096] {
        let payload: Vec<u8> = (0..len).map(|i| (i * 255) as u8).collect();
        let (_baseline, expected_allocations) = measure(|| thin_vec_from_slice(&payload));
        assert_eq!(expected_allocations.allocations, 1);
        assert_eq!(expected_allocations.deallocations, 0);
        #[cfg(target_pointer_width = "64")]
        assert_eq!(expected_allocations.live_bytes, (16 + len) as isize);

        let (mut original, allocations) = measure(|| InlineData::from(payload.as_slice()));
        assert_eq!(allocations, expected_allocations, "construct {len}");
        assert_eq!(original.as_slice(), payload);
        assert_eq!(original.capacity(), len);

        let (cloned, allocations) = measure(|| original.clone());
        assert_eq!(allocations, expected_allocations, "clone {len}");
        assert_ne!(original.as_ptr(), cloned.as_ptr());

        let bytes = original.serialize::<derse::DownwardBytes>().unwrap();
        let (decoded, allocations) = measure(|| InlineData::deserialize(bytes.as_ref()).unwrap());
        assert_eq!(allocations, expected_allocations, "decode {len}");
        assert_eq!(decoded, original);
        assert_eq!(decoded.capacity(), len);

        // The same bound must hold through ChunkMeta's optional field decoder.
        let meta = ChunkMeta {
            inline_data: Some(original.clone()),
            ..ChunkMeta::default()
        };
        let bytes = meta.serialize::<derse::DownwardBytes>().unwrap();
        let (decoded_meta, allocations) =
            measure(|| ChunkMeta::deserialize(bytes.as_ref()).unwrap());
        assert_eq!(allocations, expected_allocations, "decode metadata {len}");
        assert_eq!(decoded_meta, meta);

        original[0] = 42;
        assert_eq!(cloned.as_slice(), payload);
        assert_eq!(decoded.as_slice(), payload);

        let ((), allocations) = measure(|| original.clear());
        assert_eq!(
            allocations,
            Allocations {
                allocations: 0,
                deallocations: 1,
                live_bytes: -expected_allocations.live_bytes,
            },
            "clear {len}"
        );
        assert!(original.is_empty());
        assert_eq!(original.capacity(), 0);
    }
}

#[test]
fn incomplete_inline_data_is_rejected_before_allocating() {
    for count in [1, 3, 4, 127, 128, 4096, usize::MAX as u64] {
        let mut bytes = derse::VarInt64(count)
            .serialize::<derse::DownwardBytes>()
            .unwrap()
            .to_vec();
        bytes.extend_from_slice(&[0, 255, 0][..count.min(4) as usize - 1]);
        let (result, allocations) = measure(|| InlineData::deserialize(bytes.as_slice()));
        assert!(result.is_err(), "count {count}");
        assert_eq!(allocations, Allocations::default(), "count {count}");
    }
}

#[test]
#[cfg(target_pointer_width = "64")]
fn contiguous_metadata_is_136_bytes_without_allocations() {
    assert_eq!(size_of::<ETag>(), 24);
    assert_eq!(size_of::<FragmentChecksums>(), 16);
    assert_eq!(size_of::<ChunkMeta>(), 136);

    let (meta, allocations) = measure(|| ChunkMeta {
        etag: ETag::from(&b"1234567890abcdef"[..]),
        fragment_checksums: FragmentChecksums::from(&[123_u32][..]),
        ..ChunkMeta::default()
    });
    assert_eq!(allocations, Allocations::default());
    assert_eq!(
        size_of::<ChunkMeta>() + allocations.live_bytes as usize,
        136
    );
    assert!(meta.inline_data.is_none());
    assert_eq!(meta.fragment_checksums.as_slice(), &[123]);

    // Measure the old field's actual allocation, including ThinVec's header.
    // Replacing the 8-byte field with a 16-byte field saves 12 bytes overall.
    let (_old_checksums, old_allocations) = measure(|| thin_vec_from_slice(&[123_u32]));
    assert_eq!(old_allocations.allocations, 1);
    let previous_size = size_of::<ChunkMeta>() - size_of::<FragmentChecksums>()
        + size_of::<ThinVec<u32>>()
        + old_allocations.live_bytes as usize;
    assert_eq!(previous_size, 148);
    assert_eq!(previous_size - size_of::<ChunkMeta>(), 12);

    let bytes = meta.serialize::<derse::DownwardBytes>().unwrap();
    let (decoded, allocations) = measure(|| ChunkMeta::deserialize(bytes.as_ref()).unwrap());
    assert_eq!(allocations, Allocations::default());
    assert_eq!(decoded, meta);
}

#[test]
fn short_etags_allocate_neither_on_construction_clone_nor_decode() {
    let payload = *b"1234567890abcdef";
    for len in 0..=payload.len() {
        let expected = &payload[..len];
        let (mut original, allocations) = measure(|| ETag::from(expected));
        assert_eq!(allocations, Allocations::default(), "construct {len}");
        assert_eq!(original.as_slice(), expected);

        let (cloned, allocations) = measure(|| original.clone());
        assert_eq!(allocations, Allocations::default(), "clone {len}");
        assert_eq!(cloned.as_slice(), expected);

        let bytes = original.serialize::<derse::DownwardBytes>().unwrap();
        let (decoded, allocations) = measure(|| ETag::deserialize(bytes.as_ref()).unwrap());
        assert_eq!(allocations, Allocations::default(), "decode {len}");
        assert_eq!(decoded, original);

        if len > 0 {
            original[0] = b'X';
            assert_eq!(cloned.as_slice(), expected);
            assert_eq!(decoded.as_slice(), expected);
        }
        let ((), allocations) = measure(|| original.clear());
        assert_eq!(allocations, Allocations::default(), "clear {len}");
        assert!(original.is_empty());
    }
}

#[test]
fn long_etags_use_exactly_one_payload_allocation_and_own_their_data() {
    for len in [17, 32, 128, 1024] {
        let payload: Vec<u8> = (0..len).map(|i| (i * 37) as u8).collect();
        let expected_allocations = Allocations {
            allocations: 1,
            deallocations: 0,
            live_bytes: len as isize,
        };
        let (mut original, allocations) = measure(|| ETag::from(payload.as_slice()));
        assert_eq!(allocations, expected_allocations, "construct {len}");
        assert_eq!(original.as_slice(), payload);

        let (cloned, allocations) = measure(|| original.clone());
        assert_eq!(allocations, expected_allocations, "clone {len}");
        assert_ne!(original.as_ptr(), cloned.as_ptr());

        let bytes = original.serialize::<derse::DownwardBytes>().unwrap();
        let (decoded, allocations) = measure(|| ETag::deserialize(bytes.as_ref()).unwrap());
        assert_eq!(allocations, expected_allocations, "decode {len}");
        assert_eq!(decoded, original);
        original[0] = 255;
        assert_eq!(cloned.as_slice(), payload);
        assert_eq!(decoded.as_slice(), payload);

        let ((), allocations) = measure(|| original.clear());
        assert_eq!(
            allocations,
            Allocations {
                allocations: 0,
                deallocations: 1,
                live_bytes: -(len as isize),
            },
            "clear {len}"
        );
        assert!(original.is_empty());
    }
}

#[test]
fn long_etags_take_ownership_of_exact_capacity_vectors() {
    for len in [17, 32, 128] {
        let mut payload = Vec::with_capacity(len);
        payload.resize(len, 42);
        assert_eq!(payload.capacity(), len);
        let allocation = payload.as_ptr();
        let (etag, allocations) = measure(|| ETag::from(payload));
        assert_eq!(allocations, Allocations::default());
        assert_eq!(etag.as_ptr(), allocation);
        assert_eq!(etag.as_slice(), vec![42; len]);
    }
}

#[test]
fn etag_push_allocates_only_after_inline_capacity() {
    let (mut etag, allocations) = measure(|| {
        let mut etag = ETag::new();
        for byte in 0..16 {
            etag.push(byte);
        }
        etag
    });
    assert_eq!(allocations, Allocations::default());
    assert_eq!(etag.as_slice(), (0..16).collect::<Vec<u8>>());

    let ((), allocations) = measure(|| etag.push(16));
    assert_eq!(allocations.allocations, 1);
    assert_eq!(allocations.deallocations, 0);
    assert_eq!(allocations.live_bytes, 17);
    assert_eq!(etag.as_slice(), (0..17).collect::<Vec<u8>>());
}

#[test]
fn short_checksums_allocate_neither_on_construction_clone_nor_decode() {
    let payload = [0, u32::MAX, 0x1234_5678];
    for len in 0..=payload.len() {
        let expected = &payload[..len];
        let (mut original, allocations) = measure(|| FragmentChecksums::from(expected));
        assert_eq!(allocations, Allocations::default(), "construct {len}");
        assert_eq!(original.as_slice(), expected);

        let (cloned, allocations) = measure(|| original.clone());
        assert_eq!(allocations, Allocations::default(), "clone {len}");
        assert_eq!(cloned.as_slice(), expected);

        let (collected, allocations) =
            measure(|| expected.iter().copied().collect::<FragmentChecksums>());
        assert_eq!(allocations, Allocations::default(), "collect {len}");
        assert_eq!(collected.as_slice(), expected);

        let bytes = original.serialize::<derse::DownwardBytes>().unwrap();
        let (decoded, allocations) =
            measure(|| FragmentChecksums::deserialize(bytes.as_ref()).unwrap());
        assert_eq!(allocations, Allocations::default(), "decode {len}");
        assert_eq!(decoded, original);

        if len > 0 {
            original[0] = 42;
            assert_eq!(cloned.as_slice(), expected);
            assert_eq!(decoded.as_slice(), expected);
        }
        let ((), allocations) = measure(|| original.clear());
        assert_eq!(allocations, Allocations::default(), "clear {len}");
        assert!(original.is_empty());
    }
}

#[test]
fn heap_checksums_own_their_data_and_release_allocations() {
    for len in [4, 5, 127, 128, 1024] {
        let payload: Vec<u32> = (0..len)
            .map(|i| (i as u32).wrapping_mul(u32::MAX))
            .collect();
        let (_baseline, expected_allocations) = measure(|| thin_vec_from_slice(&payload));
        assert_eq!(expected_allocations.allocations, 1);
        assert_eq!(expected_allocations.deallocations, 0);

        let (mut original, allocations) = measure(|| FragmentChecksums::from(payload.as_slice()));
        assert_eq!(allocations, expected_allocations, "construct {len}");
        assert_eq!(original.as_slice(), payload);

        let (cloned, allocations) = measure(|| original.clone());
        assert_eq!(allocations, expected_allocations, "clone {len}");
        assert_ne!(original.as_ptr(), cloned.as_ptr());

        let bytes = original.serialize::<derse::DownwardBytes>().unwrap();
        let (decoded, allocations) =
            measure(|| FragmentChecksums::deserialize(bytes.as_ref()).unwrap());
        assert_eq!(allocations.allocations - allocations.deallocations, 1);
        assert_eq!(
            allocations.live_bytes, expected_allocations.live_bytes,
            "decode {len}"
        );
        assert_eq!(decoded, original);
        original[0] = 42;
        assert_eq!(cloned.as_slice(), payload);
        assert_eq!(decoded.as_slice(), payload);

        let ((), allocations) = measure(|| original.clear());
        assert_eq!(
            allocations,
            Allocations {
                allocations: 0,
                deallocations: 1,
                live_bytes: -expected_allocations.live_bytes,
            },
            "clear {len}"
        );
        assert!(original.is_empty());
        let ((), allocations) = measure(|| original.push(u32::MAX));
        assert_eq!(allocations, Allocations::default());
        assert_eq!(original.as_slice(), &[u32::MAX]);

        let ((), allocations) = measure(|| drop((cloned, decoded)));
        assert_eq!(
            allocations,
            Allocations {
                allocations: 0,
                deallocations: 2,
                live_bytes: -2 * expected_allocations.live_bytes,
            },
            "drop {len}"
        );
    }
}

#[test]
fn checksums_push_spills_once_then_grows_geometrically() {
    let (mut checksums, allocations) = measure(|| {
        let mut checksums = FragmentChecksums::new();
        for checksum in 0..3 {
            checksums.push(checksum);
        }
        checksums
    });
    assert_eq!(allocations, Allocations::default());
    assert_eq!(checksums.as_slice(), &[0, 1, 2]);

    let ((), spill_allocations) = measure(|| checksums.push(3));
    assert_eq!(spill_allocations.allocations, 1);
    assert_eq!(spill_allocations.deallocations, 0);
    assert_eq!(checksums.as_slice(), &[0, 1, 2, 3]);

    let ((), growth_allocations) = measure(|| {
        for checksum in 4..1024 {
            checksums.push(checksum);
        }
    });
    assert!(growth_allocations.allocations > 0);
    // A permissive logarithmic bound catches reallocating on every append.
    assert!(growth_allocations.allocations <= 16);
    assert_eq!(
        growth_allocations.allocations,
        growth_allocations.deallocations
    );
    assert_eq!(checksums.as_slice(), (0..1024).collect::<Vec<u32>>());

    let ((), allocations) = measure(|| checksums.clear());
    assert_eq!(allocations.allocations, 0);
    assert_eq!(allocations.deallocations, 1);
    assert_eq!(
        allocations.live_bytes,
        -(spill_allocations.live_bytes + growth_allocations.live_bytes)
    );
    assert!(checksums.is_empty());
}

#[test]
fn incomplete_checksums_are_rejected_before_allocating() {
    for count in [1, 3, 4, 1024, (usize::MAX / 4) as u64] {
        let mut bytes = derse::VarInt64(count)
            .serialize::<derse::DownwardBytes>()
            .unwrap()
            .to_vec();
        bytes.extend_from_slice(&[0, 0, 0]);
        let (result, allocations) = measure(|| FragmentChecksums::deserialize(bytes.as_slice()));
        assert!(result.is_err(), "count {count}");
        assert_eq!(allocations, Allocations::default(), "count {count}");
    }
}
