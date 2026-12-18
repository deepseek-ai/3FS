use super::super::Size;

/// Maximum payload size for inline chunks, stored in RocksDB metadata.
pub const CHUNK_SIZE_INLINE: Size = Size::kibibyte(8);
pub const CHUNK_SIZE_SMALL: Size = Size::kibibyte(64);
pub const CHUNK_SIZE_NORMAL: Size = Size::kibibyte(512);
pub const CHUNK_SIZE_LARGE: Size = Size::mebibyte(4);
pub const CHUNK_SIZE_ULTRA: Size = Size::mebibyte(64);
pub const CHUNK_SIZE_SHIFT: usize = 16; // 64KiB is 2^16
pub const CHUNK_SIZE_NUMBER: usize = 11; // from 64KiB to 64MiB

/// Fragment size for fine-grained read IO checksum verification (64 KiB).
pub const FRAGMENT_SIZE: usize = 64 * 1024;

/// Minimum on-disk chunk size for exact size-class allocation (32 KiB).
///
/// Below this size, data is still stored but padded to this minimum.
/// This is smaller than `CHUNK_SIZE_SMALL` (64 KiB), which is the minimum
/// for the standard power-of-two allocators.
pub const CHUNK_SIZE_EXACT_MIN: Size = Size::kibibyte(32);

/// Alignment for exact size-class chunk allocation (4 KiB).
///
/// When exact chunk allocation is enabled, the requested data size is rounded
/// up to the nearest multiple of this value to determine the chunk size.
/// This minimizes wasted space compared to the default power-of-two rounding.
pub const CHUNK_SIZE_EXACT_ALIGN: Size = Size::kibibyte(4);
