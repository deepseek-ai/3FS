/// Compute the CRC32C of the concatenation of two byte sequences, given:
/// - `crc1`: CRC32C of the first sequence
/// - `crc2`: CRC32C of the second sequence
/// - `len2`: length of the second sequence
///
/// This does NOT process any data bytes — it uses a mathematical combination.
/// Prefer `crc32c_append` when you have the actual data for the second sequence.
pub fn crc32c_combine(crc1: u32, crc2: u32, len2: usize) -> u32 {
    if len2 == 0 {
        return crc1;
    }
    crc_fast::checksum_combine(
        crc_fast::CrcAlgorithm::Crc32Iscsi,
        crc1 as u64,
        crc2 as u64,
        len2 as u64,
    ) as u32
}

/// Combine with a complete logical fragment using the cached CRC shift for 64 KiB.
pub(crate) fn crc32c_combine_full_fragment(crc1: u32, crc2: u32) -> u32 {
    use crate::FRAGMENT_SIZE;
    use std::sync::LazyLock;

    static SHIFT: LazyLock<[[u32; 256]; 4]> = LazyLock::new(|| {
        std::array::from_fn(|byte| {
            // The shift is linear over XOR. Build each byte table from the
            // shifts of its eight individual bits.
            let basis: [u32; 8] =
                std::array::from_fn(|bit| crc32c_combine(1 << (byte * 8 + bit), 0, FRAGMENT_SIZE));
            let mut table = [0; 256];
            for value in 1usize..table.len() {
                let without_lowest_bit = value & (value - 1);
                table[value] = table[without_lowest_bit] ^ basis[value.trailing_zeros() as usize];
            }
            table
        })
    });
    let [a, b, c, d] = crc1.to_le_bytes().map(usize::from);
    let shift = &*SHIFT;
    crc2 ^ shift[0][a] ^ shift[1][b] ^ shift[2][c] ^ shift[3][d]
}

/// Compute the CRC32C of the concatenation `[existing_data || new_data]` given:
/// - `existing_crc`: CRC32C of existing_data
/// - `new_data`: the actual bytes being appended
///
/// This directly hashes `new_data` using the hardware-accelerated CRC32C engine,
/// continuing from the internal state corresponding to `existing_crc`.
/// It is much faster than `crc32c_combine` because it avoids the expensive
/// GF(2) matrix multiplication and instead leverages the streaming CRC hardware.
#[inline]
pub fn crc32c_append(existing_crc: u32, new_data: &[u8]) -> u32 {
    if new_data.is_empty() {
        return existing_crc;
    }
    // CRC32-iSCSI xorout = 0xFFFFFFFF. Internal state = finalized ^ xorout.
    let internal_state = (existing_crc ^ 0xFFFFFFFF) as u64;
    let mut digest =
        crc_fast::Digest::new_with_init_state(crc_fast::CrcAlgorithm::Crc32Iscsi, internal_state);
    digest.update(new_data);
    digest.finalize() as u32
}

#[cfg(test)]
mod tests {
    use super::*;
    use rand::RngExt;
    use std::hint::black_box;
    use std::time::Instant;

    const FRAGMENT_SIZE: usize = 64 * 1024; // 65536, matching production FRAGMENT_SIZE

    /// Simulates `update_checksums_for_rewrite`: iterate FRAGMENT_SIZE chunks,
    /// accumulate CRC via combine, compare against full-data CRC.
    fn crc32c_combine_fragments(data: &[u8], combine_fn: fn(u32, u32, usize) -> u32) -> u32 {
        let mut checksum = 0u32;
        for fragment in data.chunks(FRAGMENT_SIZE) {
            checksum = combine_fn(checksum, crc32c::crc32c(fragment), fragment.len());
        }
        checksum
    }

    #[test]
    fn test_fragment_accumulation() {
        let mut rng = rand::rng();
        let total_sizes = [
            FRAGMENT_SIZE,             // 1 full fragment (64 KiB)
            FRAGMENT_SIZE * 2,         // 2 full fragments
            FRAGMENT_SIZE * 3 + 12345, // 3 full + partial
            FRAGMENT_SIZE * 8,         // 512 KiB (CHUNK_SIZE_NORMAL)
            123,                       // less than one fragment
            FRAGMENT_SIZE - 1,         // just short of one full fragment
        ];
        for &total_size in &total_sizes {
            let data: Vec<u8> = (0..total_size).map(|_| rng.random()).collect();
            let expected = crc32c::crc32c(&data);
            assert_eq!(
                expected,
                crc32c_combine_fragments(&data, crc32c::crc32c_combine),
                "crc32c crate: size={total_size}"
            );
            assert_eq!(
                expected,
                crc32c_combine_fragments(&data, crc32c_combine),
                "crc_fast: size={total_size}"
            );
            assert_eq!(
                expected,
                crc32c_combine_fragments(&data, |crc1, crc2, len| {
                    if len == FRAGMENT_SIZE {
                        crc32c_combine_full_fragment(crc1, crc2)
                    } else {
                        crc32c_combine(crc1, crc2, len)
                    }
                }),
                "cached full-fragment shift: size={total_size}"
            );
        }
    }

    #[test]
    fn test_partial_fragment_completion() {
        // Mimics `update_for_append` partial-fragment path.
        let mut rng = rand::rng();
        for _ in 0..100 {
            let existing_len = rng.random_range(FRAGMENT_SIZE + 1..FRAGMENT_SIZE * 3);
            let existing: Vec<u8> = (0..existing_len).map(|_| rng.random()).collect();
            let existing_crc = crc32c::crc32c(&existing);

            let new_len = rng.random_range(1..FRAGMENT_SIZE + 5000);
            let new_data: Vec<u8> = (0..new_len).map(|_| rng.random()).collect();
            let mut combined = existing.clone();
            combined.extend_from_slice(&new_data);
            let expected = crc32c::crc32c(&combined);

            let last_fragment_len = existing_len % FRAGMENT_SIZE;
            let fragment_len = std::cmp::min(FRAGMENT_SIZE - last_fragment_len, new_len);
            let partial_crc = crc32c::crc32c(&new_data[..fragment_len]);

            let mut checksum = existing_crc;
            let mut checksum_new = existing_crc;
            checksum = crc32c::crc32c_combine(checksum, partial_crc, fragment_len);
            checksum_new = crc32c_combine(checksum_new, partial_crc, fragment_len);
            assert_eq!(checksum, checksum_new, "partial fragment step");

            for fragment in new_data[fragment_len..].chunks(FRAGMENT_SIZE) {
                let c = crc32c::crc32c(fragment);
                checksum = crc32c::crc32c_combine(checksum, c, fragment.len());
                checksum_new = crc32c_combine(checksum_new, c, fragment.len());
            }
            assert_eq!(expected, checksum, "partial+full: crate");
            assert_eq!(expected, checksum_new, "partial+full: crc_fast");
        }
    }

    #[test]
    fn test_zero_padding() {
        // Mimics safe_write gap-filling path.
        let mut rng = rand::rng();
        for _ in 0..100 {
            let original_size = rng.random_range(1..FRAGMENT_SIZE);
            let gap_size = rng.random_range(1..FRAGMENT_SIZE);
            let data_size = rng.random_range(1..FRAGMENT_SIZE);

            let original: Vec<u8> = (0..original_size).map(|_| rng.random()).collect();
            let zeros = vec![0u8; gap_size];
            let data: Vec<u8> = (0..data_size).map(|_| rng.random()).collect();

            let orig_crc = crc32c::crc32c(&original);
            let zeros_crc = crc32c::crc32c(&zeros);
            let data_crc = crc32c::crc32c(&data);

            let mut full = original.clone();
            full.extend_from_slice(&zeros);
            full.extend_from_slice(&data);
            let expected = crc32c::crc32c(&full);

            let after_gap = crc32c::crc32c_combine(orig_crc, zeros_crc, gap_size);
            let final_ref = crc32c::crc32c_combine(after_gap, data_crc, data_size);

            let after_gap = crc32c_combine(orig_crc, zeros_crc, gap_size);
            let final_new = crc32c_combine(after_gap, data_crc, data_size);

            assert_eq!(expected, final_ref, "zero padding: crate");
            assert_eq!(expected, final_new, "zero padding: crc_fast");
        }
    }

    #[test]
    fn test_edge_cases() {
        // len2 = 0
        assert_eq!(crc32c_combine(0, 0, 0), crc32c::crc32c_combine(0, 0, 0));
        assert_eq!(
            crc32c_combine(0xDEADBEEF, 0, 0),
            crc32c::crc32c_combine(0xDEADBEEF, 0, 0)
        );
        assert_eq!(
            crc32c_combine(0xCAFEBABE, 0x12345678, 0),
            crc32c::crc32c_combine(0xCAFEBABE, 0x12345678, 0)
        );

        // Single byte
        let b: [u8; 1] = [0x42];
        let crc_b = crc32c::crc32c(&b);
        assert_eq!(
            crc32c_combine(0, crc_b, 1),
            crc32c::crc32c_combine(0, crc_b, 1)
        );

        // FRAGMENT_SIZE with real CRC values
        let mut rng = rand::rng();
        let a: Vec<u8> = (0..FRAGMENT_SIZE).map(|_| rng.random()).collect();
        let b: Vec<u8> = (0..FRAGMENT_SIZE).map(|_| rng.random()).collect();
        let crc_a = crc32c::crc32c(&a);
        let crc_b = crc32c::crc32c(&b);
        assert_eq!(
            crc32c_combine(crc_a, crc_b, FRAGMENT_SIZE),
            crc32c::crc32c_combine(crc_a, crc_b, FRAGMENT_SIZE)
        );

        // Large len2
        for &len2 in &[FRAGMENT_SIZE, FRAGMENT_SIZE * 4, FRAGMENT_SIZE * 8] {
            assert_eq!(
                crc32c_combine(crc_a, crc_b, len2),
                crc32c::crc32c_combine(crc_a, crc_b, len2),
                "len2={len2}"
            );
        }
    }

    /// Correctness test for `crc32c_append`: verify it produces the same result
    /// as computing CRC32C on the concatenated data directly.
    #[test]
    fn test_crc32c_append_correctness() {
        let mut rng = rand::rng();

        // Edge cases
        assert_eq!(crc32c_append(0, &[]), 0);
        assert_eq!(
            crc32c_append(0, b"hello"),
            crc_fast::crc32_iscsi(b"hello") as u32
        );

        let sizes = [
            (0, 1),
            (1, 1),
            (100, 100),
            (FRAGMENT_SIZE, FRAGMENT_SIZE),
            (FRAGMENT_SIZE * 3, FRAGMENT_SIZE),
            (FRAGMENT_SIZE, FRAGMENT_SIZE * 3 + 12345),
            (FRAGMENT_SIZE * 8, FRAGMENT_SIZE * 8),
            (1, FRAGMENT_SIZE * 64),
        ];

        for &(existing_len, append_len) in &sizes {
            let existing: Vec<u8> = (0..existing_len).map(|_| rng.random()).collect();
            let append: Vec<u8> = (0..append_len).map(|_| rng.random()).collect();

            let mut combined = existing.clone();
            combined.extend_from_slice(&append);
            let expected = crc_fast::crc32_iscsi(&combined) as u32;

            let existing_crc = crc_fast::crc32_iscsi(&existing) as u32;
            let result = crc32c_append(existing_crc, &append);

            assert_eq!(
                expected, result,
                "crc32c_append mismatch: existing_len={existing_len} append_len={append_len}"
            );

            // Also verify against crc32c_combine for consistency
            let append_crc = crc_fast::crc32_iscsi(&append) as u32;
            let combine_result = crc32c_combine(existing_crc, append_crc, append_len);
            assert_eq!(
                expected, combine_result,
                "crc32c_combine mismatch: existing_len={existing_len} append_len={append_len}"
            );
        }

        // Random test with many iterations
        for _ in 0..200 {
            let existing_len = rng.random_range(0..FRAGMENT_SIZE * 4);
            let append_len = rng.random_range(1..FRAGMENT_SIZE * 4);

            let existing: Vec<u8> = (0..existing_len).map(|_| rng.random()).collect();
            let append: Vec<u8> = (0..append_len).map(|_| rng.random()).collect();

            let mut combined = existing.clone();
            combined.extend_from_slice(&append);
            let expected = crc_fast::crc32_iscsi(&combined) as u32;

            let existing_crc = crc_fast::crc32_iscsi(&existing) as u32;
            let result = crc32c_append(existing_crc, &append);

            assert_eq!(
                expected, result,
                "random: existing_len={existing_len} append_len={append_len}"
            );
        }
    }

    /// Performance: crc32c_append vs crc32c_combine vs direct full-data hash.
    #[test]
    fn test_perf_crc32c_append() {
        let mut rng = rand::rng();
        let n = 1000;

        let cases = [
            (FRAGMENT_SIZE * 8, FRAGMENT_SIZE), // 512 KiB existing + 64 KiB append
            (FRAGMENT_SIZE * 8, FRAGMENT_SIZE * 4), // 512 KiB + 256 KiB
            (FRAGMENT_SIZE * 64, FRAGMENT_SIZE), // 4 MiB + 64 KiB
            (FRAGMENT_SIZE * 64, FRAGMENT_SIZE * 8), // 4 MiB + 512 KiB
        ];

        println!("\n=== crc32c_append vs crc32c_combine ===");
        for &(existing_len, append_len) in &cases {
            let existing: Vec<u8> = (0..existing_len).map(|_| rng.random()).collect();
            let append: Vec<u8> = (0..append_len).map(|_| rng.random()).collect();
            let existing_crc = crc_fast::crc32_iscsi(&existing) as u32;
            let append_crc = crc_fast::crc32_iscsi(&append) as u32;

            // Warmup
            for _ in 0..10 {
                black_box(crc32c_append(existing_crc, &append));
                black_box(crc32c_combine(existing_crc, append_crc, append_len));
            }

            // crc32c_append (direct hardware hash on new data)
            let start = Instant::now();
            for _ in 0..n {
                black_box(crc32c_append(existing_crc, &append));
            }
            let t_append = start.elapsed();

            // crc32c_combine (GF(2) matrix math, no data processing)
            let start = Instant::now();
            for _ in 0..n {
                black_box(crc32c_combine(existing_crc, append_crc, append_len));
            }
            let t_combine = start.elapsed();

            println!(
                "  existing={} KiB + append={} KiB:",
                existing_len / 1024,
                append_len / 1024,
            );
            println!(
                "    crc32c_append:  {:>8.0}ns/op",
                t_append.as_nanos() as f64 / n as f64
            );
            println!(
                "    crc32c_combine: {:>8.0}ns/op  ({:.2}x vs append)",
                t_combine.as_nanos() as f64 / n as f64,
                t_append.as_nanos() as f64 / t_combine.as_nanos().max(1) as f64
            );
        }
    }

    #[test]
    fn test_perf_combine() {
        use std::time::Instant;
        let mut rng = rand::rng();

        let n = 1000;
        let data: Vec<(u32, u32, usize)> = (0..n)
            .map(|_| {
                let a: Vec<u8> = (0..FRAGMENT_SIZE).map(|_| rng.random()).collect();
                let b: Vec<u8> = (0..FRAGMENT_SIZE).map(|_| rng.random()).collect();
                (crc32c::crc32c(&a), crc32c::crc32c(&b), FRAGMENT_SIZE)
            })
            .collect();

        for &(c1, c2, len) in &data {
            crc32c::crc32c_combine(c1, c2, len);
            crc32c_combine(c1, c2, len);
        }

        let start = Instant::now();
        for &(c1, c2, len) in &data {
            let _ = crc32c::crc32c_combine(c1, c2, len);
        }
        let t_crate = start.elapsed();

        let start = Instant::now();
        for &(c1, c2, len) in &data {
            let _ = crc32c_combine(c1, c2, len);
        }
        let t_fast = start.elapsed();

        println!(
            "crc32c_combine: crate={:.2}ns/op  crc_fast={:.2}ns/op  speedup={:.2}x",
            t_crate.as_nanos() as f64 / n as f64,
            t_fast.as_nanos() as f64 / n as f64,
            t_crate.as_nanos() as f64 / t_fast.as_nanos().max(1) as f64
        );
    }

    #[test]
    fn test_perf_checksum() {
        use std::time::Instant;
        let mut rng = rand::rng();

        let buf: Vec<u8> = (0..FRAGMENT_SIZE).map(|_| rng.random()).collect();
        let n = 1000;

        for _ in 0..10 {
            let _ = crc32c::crc32c(&buf);
            let _ = crc_fast::crc32_iscsi(&buf);
        }

        let start = Instant::now();
        for _ in 0..n {
            let _ = crc32c::crc32c(&buf);
        }
        let t_crate = start.elapsed();

        let start = Instant::now();
        for _ in 0..n {
            let _ = crc_fast::crc32_iscsi(&buf);
        }
        let t_fast = start.elapsed();

        println!(
            "crc32c checksum: crate={:.2}ns/op  crc_fast={:.2}ns/op  speedup={:.2}x",
            t_crate.as_nanos() as f64 / n as f64,
            t_fast.as_nanos() as f64 / n as f64,
            t_crate.as_nanos() as f64 / t_fast.as_nanos().max(1) as f64
        );
    }

    // =========================================================================
    // Tests below verify that direct crc32c computation can replace crc32c_combine
    // in scenarios where the full data is available.
    // =========================================================================

    /// Helper: compute overall checksum using the fragment-combine approach
    /// (current production pattern in `update_checksums_for_rewrite`).
    /// Returns (overall_checksum, fragment_checksums).
    fn checksum_via_combine(data: &[u8]) -> (u32, Vec<u32>) {
        let mut checksum = 0u32;
        let mut fragment_checksums = Vec::new();
        for fragment in data.chunks(FRAGMENT_SIZE) {
            let fragment_crc = crc32c::crc32c(fragment);
            checksum = crc32c::crc32c_combine(checksum, fragment_crc, fragment.len());
            fragment_checksums.push(fragment_crc);
        }
        (checksum, fragment_checksums)
    }

    /// Helper: compute overall checksum by directly hashing all data at once
    /// using crc_fast (the proposed replacement for the combine step).
    /// Still computes fragment_checksums individually for per-fragment integrity.
    /// Returns (overall_checksum, fragment_checksums).
    fn checksum_via_direct(data: &[u8]) -> (u32, Vec<u32>) {
        let checksum = crc_fast::crc32_iscsi(data) as u32;
        let mut fragment_checksums = Vec::new();
        for fragment in data.chunks(FRAGMENT_SIZE) {
            fragment_checksums.push(crc_fast::crc32_iscsi(fragment) as u32);
        }
        (checksum, fragment_checksums)
    }

    /// Correctness: verify that direct crc_fast::crc32_iscsi on full data produces
    /// the same result as the fragment-combine approach for various data sizes.
    #[test]
    fn test_direct_vs_combine_correctness() {
        let mut rng = rand::rng();

        let sizes = [
            0,                         // empty
            1,                         // 1 byte
            4096,                      // 4 KiB (inline size)
            FRAGMENT_SIZE - 1,         // just under one fragment
            FRAGMENT_SIZE,             // exactly one fragment (64 KiB)
            FRAGMENT_SIZE + 1,         // one fragment + 1 byte
            FRAGMENT_SIZE * 2,         // two full fragments (128 KiB)
            FRAGMENT_SIZE * 3 + 12345, // 3 full + partial
            FRAGMENT_SIZE * 8,         // 512 KiB (CHUNK_SIZE_NORMAL)
            FRAGMENT_SIZE * 16,        // 1 MiB
            FRAGMENT_SIZE * 64,        // 4 MiB (CHUNK_SIZE_LARGE)
            FRAGMENT_SIZE * 128,       // 8 MiB
        ];

        for &size in &sizes {
            let data: Vec<u8> = (0..size).map(|_| rng.random()).collect();

            let (combine_checksum, combine_fragments) = checksum_via_combine(&data);
            let (direct_checksum, direct_fragments) = checksum_via_direct(&data);

            // Verify overall checksum matches
            assert_eq!(
                combine_checksum, direct_checksum,
                "Overall checksum mismatch for size={size}: combine={combine_checksum:#010x} direct={direct_checksum:#010x}"
            );

            // Also verify against crc32c crate's direct computation
            let crc32c_direct = crc32c::crc32c(&data);
            assert_eq!(
                combine_checksum, crc32c_direct,
                "combine vs crc32c::crc32c mismatch for size={size}"
            );
            assert_eq!(
                direct_checksum, crc32c_direct,
                "crc_fast direct vs crc32c::crc32c mismatch for size={size}"
            );

            // Fragment checksums should also match
            assert_eq!(
                combine_fragments, direct_fragments,
                "Fragment checksum mismatch for size={size}"
            );
        }
    }

    /// Correctness: verify the append scenario.
    /// In `update_for_append`, we have existing data with known checksum and
    /// new data being appended. The combine approach incrementally updates checksum.
    /// The direct approach would recompute checksum from scratch on full data,
    /// OR compute crc_fast on just the new data and combine once.
    #[test]
    fn test_direct_vs_combine_append_correctness() {
        let mut rng = rand::rng();

        for _ in 0..100 {
            let existing_len = rng.random_range(1..FRAGMENT_SIZE * 4);
            let append_len = rng.random_range(1..FRAGMENT_SIZE * 4);

            let existing: Vec<u8> = (0..existing_len).map(|_| rng.random()).collect();
            let append: Vec<u8> = (0..append_len).map(|_| rng.random()).collect();

            let mut full_data = existing.clone();
            full_data.extend_from_slice(&append);

            // Method 1: combine approach (production pattern)
            let (combine_result, _) = checksum_via_combine(&full_data);

            // Method 2: direct computation on full data
            let direct_result = crc_fast::crc32_iscsi(&full_data) as u32;

            // Method 3: compute existing CRC + new data CRC + single combine
            let existing_crc = crc_fast::crc32_iscsi(&existing) as u32;
            let append_crc = crc_fast::crc32_iscsi(&append) as u32;
            let single_combine_result = crc32c_combine(existing_crc, append_crc, append_len);

            assert_eq!(
                combine_result, direct_result,
                "combine vs direct: existing_len={existing_len} append_len={append_len}"
            );
            assert_eq!(
                combine_result, single_combine_result,
                "combine vs single_combine: existing_len={existing_len} append_len={append_len}"
            );
        }
    }

    /// Correctness: safe_write gap-filling scenario.
    /// Original data + zero padding + new data.
    /// Verify that direct computation matches the multi-step combine.
    #[test]
    fn test_direct_vs_combine_gap_fill_correctness() {
        let mut rng = rand::rng();

        for _ in 0..100 {
            let original_size = rng.random_range(1..FRAGMENT_SIZE * 2);
            let gap_size = rng.random_range(1..FRAGMENT_SIZE * 2);
            let data_size = rng.random_range(1..FRAGMENT_SIZE * 2);

            let original: Vec<u8> = (0..original_size).map(|_| rng.random()).collect();
            let zeros = vec![0u8; gap_size];
            let data: Vec<u8> = (0..data_size).map(|_| rng.random()).collect();

            let mut full = original.clone();
            full.extend_from_slice(&zeros);
            full.extend_from_slice(&data);

            // Method 1: multi-step combine (production pattern in safe_write)
            let orig_crc = crc32c::crc32c(&original);
            let zeros_crc = crc32c::crc32c(&zeros);
            let data_crc = crc32c::crc32c(&data);
            let multi_combine = crc32c::crc32c_combine(
                crc32c::crc32c_combine(orig_crc, zeros_crc, gap_size),
                data_crc,
                data_size,
            );

            // Method 2: direct computation on full assembled data
            let direct = crc_fast::crc32_iscsi(&full) as u32;

            // Method 3: single combine (existing + appended portion)
            let orig_crc_fast = crc_fast::crc32_iscsi(&original) as u32;
            let mut appended = zeros.clone();
            appended.extend_from_slice(&data);
            let append_crc = crc_fast::crc32_iscsi(&appended) as u32;
            let single_combine = crc32c_combine(orig_crc_fast, append_crc, gap_size + data_size);

            assert_eq!(
                multi_combine, direct,
                "multi_combine vs direct: orig={original_size} gap={gap_size} data={data_size}"
            );
            assert_eq!(
                multi_combine, single_combine,
                "multi_combine vs single_combine: orig={original_size} gap={gap_size} data={data_size}"
            );
        }
    }

    // =========================================================================
    // Performance tests: compare combine-based approach vs direct computation
    // =========================================================================

    /// Performance: update_checksums_for_rewrite scenario.
    /// Compare:
    ///   (A) fragment-by-fragment crc32c + combine (current production code)
    ///   (B) crc_fast direct checksum on full data + fragment checksums separately
    ///   (C) crc32c crate direct checksum on full data + fragment checksums separately
    #[test]
    fn test_perf_rewrite_direct_vs_combine() {
        let mut rng = rand::rng();
        let n = 200;

        let sizes = [
            FRAGMENT_SIZE,       // 64 KiB - 1 fragment
            FRAGMENT_SIZE * 8,   // 512 KiB - 8 fragments
            FRAGMENT_SIZE * 64,  // 4 MiB - 64 fragments
            FRAGMENT_SIZE * 128, // 8 MiB - 128 fragments
        ];

        for &size in &sizes {
            let data: Vec<u8> = (0..size).map(|_| rng.random()).collect();

            // Warmup
            for _ in 0..5 {
                black_box(checksum_via_combine(&data));
                black_box(checksum_via_direct(&data));
            }

            // Method A: fragment crc32c + combine (current production)
            let start = Instant::now();
            for _ in 0..n {
                let mut checksum = 0u32;
                for fragment in data.chunks(FRAGMENT_SIZE) {
                    let fragment_crc = black_box(crc32c::crc32c(fragment));
                    checksum = crc32c::crc32c_combine(checksum, fragment_crc, fragment.len());
                }
                black_box(checksum);
            }
            let t_combine = start.elapsed();

            // Method B: crc_fast direct on full data + crc_fast per fragment
            let start = Instant::now();
            for _ in 0..n {
                let checksum = black_box(crc_fast::crc32_iscsi(&data) as u32);
                for fragment in data.chunks(FRAGMENT_SIZE) {
                    black_box(crc_fast::crc32_iscsi(fragment) as u32);
                }
                black_box(checksum);
            }
            let t_direct_crc_fast = start.elapsed();

            // Method C: crc32c crate direct on full data + crc32c crate per fragment
            let start = Instant::now();
            for _ in 0..n {
                let checksum = black_box(crc32c::crc32c(&data));
                for fragment in data.chunks(FRAGMENT_SIZE) {
                    black_box(crc32c::crc32c(fragment));
                }
                black_box(checksum);
            }
            let t_direct_crc32c_crate = start.elapsed();

            // Method D: crc_fast direct on full data only (no per-fragment computation)
            // This represents the case where we skip fragment checksums entirely
            let start = Instant::now();
            for _ in 0..n {
                black_box(crc_fast::crc32_iscsi(&data) as u32);
            }
            let t_direct_only = start.elapsed();

            let num_fragments = size.div_ceil(FRAGMENT_SIZE);
            println!(
                "\n--- size={} ({} fragments) ---",
                if size >= 1024 * 1024 {
                    format!("{} MiB", size / 1024 / 1024)
                } else {
                    format!("{} KiB", size / 1024)
                },
                num_fragments
            );
            println!(
                "  (A) fragment crc32c + combine:       {:>8.0}ns/op",
                t_combine.as_nanos() as f64 / n as f64
            );
            println!(
                "  (B) crc_fast direct + fragments:     {:>8.0}ns/op  ({:.2}x vs A)",
                t_direct_crc_fast.as_nanos() as f64 / n as f64,
                t_combine.as_nanos() as f64 / t_direct_crc_fast.as_nanos().max(1) as f64
            );
            println!(
                "  (C) crc32c crate direct + fragments: {:>8.0}ns/op  ({:.2}x vs A)",
                t_direct_crc32c_crate.as_nanos() as f64 / n as f64,
                t_combine.as_nanos() as f64 / t_direct_crc32c_crate.as_nanos().max(1) as f64
            );
            println!(
                "  (D) crc_fast direct only (no frags): {:>8.0}ns/op  ({:.2}x vs A)",
                t_direct_only.as_nanos() as f64 / n as f64,
                t_combine.as_nanos() as f64 / t_direct_only.as_nanos().max(1) as f64
            );
        }
    }

    /// Performance: append scenario.
    /// Compare:
    ///   (A) per-fragment crc32c + combine (production code)
    ///   (B) crc_fast on full assembled data (if we have it)
    ///   (C) crc_fast on existing + crc_fast on append + single combine
    #[test]
    fn test_perf_append_direct_vs_combine() {
        let mut rng = rand::rng();
        let n = 500;

        let cases = [
            // (existing_len, append_len)
            (FRAGMENT_SIZE * 8, FRAGMENT_SIZE), // 512 KiB + 64 KiB append
            (FRAGMENT_SIZE * 8, FRAGMENT_SIZE * 4), // 512 KiB + 256 KiB append
            (FRAGMENT_SIZE * 64, FRAGMENT_SIZE), // 4 MiB + 64 KiB append
            (FRAGMENT_SIZE * 64, FRAGMENT_SIZE * 8), // 4 MiB + 512 KiB append
        ];

        for &(existing_len, append_len) in &cases {
            let existing: Vec<u8> = (0..existing_len).map(|_| rng.random()).collect();
            let append: Vec<u8> = (0..append_len).map(|_| rng.random()).collect();
            let mut full_data = existing.clone();
            full_data.extend_from_slice(&append);

            let existing_crc = crc_fast::crc32_iscsi(&existing) as u32;

            // Warmup
            for _ in 0..5 {
                black_box(checksum_via_combine(&full_data));
                black_box(crc_fast::crc32_iscsi(&full_data));
            }

            // Method A: combine from scratch on full data (worst case, like rewrite)
            let start = Instant::now();
            for _ in 0..n {
                let mut checksum = 0u32;
                for fragment in full_data.chunks(FRAGMENT_SIZE) {
                    let c = black_box(crc32c::crc32c(fragment));
                    checksum = crc32c::crc32c_combine(checksum, c, fragment.len());
                }
                black_box(checksum);
            }
            let t_combine_full = start.elapsed();

            // Method B: direct crc_fast on full data (requires full data in memory)
            let start = Instant::now();
            for _ in 0..n {
                black_box(crc_fast::crc32_iscsi(&full_data) as u32);
            }
            let t_direct_full = start.elapsed();

            // Method C: existing_crc is known, compute only append crc and combine once
            let start = Instant::now();
            for _ in 0..n {
                let append_crc = black_box(crc_fast::crc32_iscsi(&append) as u32);
                let result = crc32c_combine(existing_crc, append_crc, append_len);
                black_box(result);
            }
            let t_single_combine = start.elapsed();

            // Method D: existing_crc is known, fragment-combine just the append portion
            let start = Instant::now();
            for _ in 0..n {
                let mut checksum = existing_crc;
                for fragment in append.chunks(FRAGMENT_SIZE) {
                    let c = black_box(crc32c::crc32c(fragment));
                    checksum = crc32c::crc32c_combine(checksum, c, fragment.len());
                }
                black_box(checksum);
            }
            let t_combine_append_only = start.elapsed();

            println!(
                "\n--- existing={} KiB + append={} KiB ---",
                existing_len / 1024,
                append_len / 1024,
            );
            println!(
                "  (A) fragment combine (full rebuild): {:>8.0}ns/op",
                t_combine_full.as_nanos() as f64 / n as f64
            );
            println!(
                "  (B) crc_fast direct (full data):     {:>8.0}ns/op  ({:.2}x vs A)",
                t_direct_full.as_nanos() as f64 / n as f64,
                t_combine_full.as_nanos() as f64 / t_direct_full.as_nanos().max(1) as f64
            );
            println!(
                "  (C) crc_fast append + 1 combine:     {:>8.0}ns/op  ({:.2}x vs A)",
                t_single_combine.as_nanos() as f64 / n as f64,
                t_combine_full.as_nanos() as f64 / t_single_combine.as_nanos().max(1) as f64
            );
            println!(
                "  (D) fragment combine (append only):  {:>8.0}ns/op  ({:.2}x vs A)",
                t_combine_append_only.as_nanos() as f64 / n as f64,
                t_combine_full.as_nanos() as f64 / t_combine_append_only.as_nanos().max(1) as f64
            );
        }
    }

    /// Performance: isolated combine operation cost.
    /// Shows cost of crc32c_combine itself (without any data hashing)
    /// to quantify the overhead that can be eliminated.
    #[test]
    fn test_perf_combine_overhead() {
        let mut rng = rand::rng();
        let n = 1000;

        // Pre-generate random CRC pairs
        let pairs: Vec<(u32, u32)> = (0..n)
            .map(|_| (rng.random::<u32>(), rng.random::<u32>()))
            .collect();

        // Warmup
        for &(c1, c2) in pairs.iter().take(100) {
            black_box(crc32c::crc32c_combine(c1, c2, FRAGMENT_SIZE));
            black_box(crc32c_combine(c1, c2, FRAGMENT_SIZE));
        }

        // crc32c crate combine
        let start = Instant::now();
        for &(c1, c2) in &pairs {
            black_box(crc32c::crc32c_combine(c1, c2, FRAGMENT_SIZE));
        }
        let t_crate_combine = start.elapsed();

        // crc_fast combine
        let start = Instant::now();
        for &(c1, c2) in &pairs {
            black_box(crc32c_combine(c1, c2, FRAGMENT_SIZE));
        }
        let t_fast_combine = start.elapsed();

        println!("\n--- crc32c_combine overhead (no data hashing, len2=64KiB) ---");
        println!(
            "  crc32c crate combine: {:.1}ns/op",
            t_crate_combine.as_nanos() as f64 / n as f64
        );
        println!(
            "  crc_fast combine:     {:.1}ns/op",
            t_fast_combine.as_nanos() as f64 / n as f64
        );
        println!(
            "  speedup: {:.2}x",
            t_crate_combine.as_nanos() as f64 / t_fast_combine.as_nanos().max(1) as f64
        );

        // Now show what N combines cost vs one direct hash of equivalent data
        for num_fragments in [8, 64, 128] {
            let data_size = num_fragments * FRAGMENT_SIZE;
            let data: Vec<u8> = (0..data_size).map(|_| rng.random()).collect();

            // Cost of N combines only (data hashing already done)
            let start = Instant::now();
            for _ in 0..n {
                let mut checksum = 0u32;
                for i in 0..num_fragments {
                    checksum = black_box(crc32c::crc32c_combine(
                        checksum,
                        pairs[i % pairs.len()].0,
                        FRAGMENT_SIZE,
                    ));
                }
                black_box(checksum);
            }
            let t_n_combines = start.elapsed();

            // Cost of one direct hash
            let start = Instant::now();
            for _ in 0..n {
                black_box(crc_fast::crc32_iscsi(&data) as u32);
            }
            let t_direct = start.elapsed();

            // Cost of one direct hash with crc32c crate
            let start = Instant::now();
            for _ in 0..n {
                black_box(crc32c::crc32c(&data));
            }
            let t_direct_crc32c = start.elapsed();

            println!(
                "\n  {num_fragments} fragments ({} KiB data):",
                data_size / 1024
            );
            println!(
                "    {num_fragments}x crc32c_combine:      {:>8.0}ns",
                t_n_combines.as_nanos() as f64 / n as f64
            );
            println!(
                "    1x crc_fast direct hash:    {:>8.0}ns  (saves {:.0}ns = {:.1}x)",
                t_direct.as_nanos() as f64 / n as f64,
                (t_n_combines.as_nanos() as f64 - t_direct.as_nanos() as f64) / n as f64,
                t_n_combines.as_nanos() as f64 / t_direct.as_nanos().max(1) as f64
            );
            println!(
                "    1x crc32c crate direct:     {:>8.0}ns  (saves {:.0}ns = {:.1}x)",
                t_direct_crc32c.as_nanos() as f64 / n as f64,
                (t_n_combines.as_nanos() as f64 - t_direct_crc32c.as_nanos() as f64) / n as f64,
                t_n_combines.as_nanos() as f64 / t_direct_crc32c.as_nanos().max(1) as f64
            );
        }
    }

    /// Performance: end-to-end update_checksums_for_rewrite simulation.
    /// This is the most important benchmark — it measures the full cost of
    /// computing both overall checksum AND per-fragment checksums.
    ///
    /// Key insight: even if we replace combine with direct computation for the
    /// overall checksum, we still need per-fragment checksums. So the question is:
    ///   Cost(N fragment hashes + N combines) vs Cost(1 full hash + N fragment hashes)
    /// The savings = N combines - 1 full hash (since fragment hashes are needed either way).
    #[test]
    fn test_perf_end_to_end_rewrite() {
        let mut rng = rand::rng();
        let n = 30;

        let sizes = [
            FRAGMENT_SIZE * 8,    // 512 KiB
            FRAGMENT_SIZE * 64,   // 4 MiB
            FRAGMENT_SIZE * 128,  // 8 MiB
            FRAGMENT_SIZE * 512,  // 32 MiB
            FRAGMENT_SIZE * 1024, // 64 MiB (CHUNK_SIZE_ULTRA)
        ];

        println!("\n=== End-to-end update_checksums_for_rewrite ===");
        println!("Comparing full cost: hashing + combine vs hashing + direct");

        for &size in &sizes {
            let data: Vec<u8> = (0..size).map(|_| rng.random()).collect();
            let num_fragments = size.div_ceil(FRAGMENT_SIZE);

            // Warmup
            for _ in 0..3 {
                let mut checksum = 0u32;
                for fragment in data.chunks(FRAGMENT_SIZE) {
                    let c = crc32c::crc32c(fragment);
                    checksum = crc32c::crc32c_combine(checksum, c, fragment.len());
                }
                black_box(checksum);
                black_box(crc_fast::crc32_iscsi(&data));
            }

            // Current production: N fragment hashes (crc32c crate) + N combines
            let start = Instant::now();
            for _ in 0..n {
                let mut checksum = 0u32;
                let mut fragment_checksums = Vec::with_capacity(num_fragments);
                for fragment in data.chunks(FRAGMENT_SIZE) {
                    let fragment_crc = crc32c::crc32c(fragment);
                    checksum = crc32c::crc32c_combine(checksum, fragment_crc, fragment.len());
                    fragment_checksums.push(fragment_crc);
                }
                black_box((checksum, fragment_checksums));
            }
            let t_current = start.elapsed();

            // Proposed: 1 direct hash (crc_fast) + N fragment hashes (crc_fast)
            let start = Instant::now();
            for _ in 0..n {
                let checksum = crc_fast::crc32_iscsi(&data) as u32;
                let mut fragment_checksums = Vec::with_capacity(num_fragments);
                for fragment in data.chunks(FRAGMENT_SIZE) {
                    fragment_checksums.push(crc_fast::crc32_iscsi(fragment) as u32);
                }
                black_box((checksum, fragment_checksums));
            }
            let t_proposed_crc_fast = start.elapsed();

            // Alternative: 1 direct hash (crc32c crate) + N fragment hashes (crc32c crate)
            let start = Instant::now();
            for _ in 0..n {
                let checksum = crc32c::crc32c(&data);
                let mut fragment_checksums = Vec::with_capacity(num_fragments);
                for fragment in data.chunks(FRAGMENT_SIZE) {
                    fragment_checksums.push(crc32c::crc32c(fragment));
                }
                black_box((checksum, fragment_checksums));
            }
            let t_proposed_crc32c = start.elapsed();

            println!(
                "\n  size={} ({} fragments):",
                if size >= 1024 * 1024 {
                    format!("{} MiB", size / 1024 / 1024)
                } else {
                    format!("{} KiB", size / 1024)
                },
                num_fragments
            );
            println!(
                "    Current (N hashes + N combines):   {:>10.0}ns/op",
                t_current.as_nanos() as f64 / n as f64
            );
            println!(
                "    Proposed crc_fast (1+N hashes):    {:>10.0}ns/op  ({:.2}x speedup)",
                t_proposed_crc_fast.as_nanos() as f64 / n as f64,
                t_current.as_nanos() as f64 / t_proposed_crc_fast.as_nanos().max(1) as f64
            );
            println!(
                "    Proposed crc32c crate (1+N hash):  {:>10.0}ns/op  ({:.2}x speedup)",
                t_proposed_crc32c.as_nanos() as f64 / n as f64,
                t_current.as_nanos() as f64 / t_proposed_crc32c.as_nanos().max(1) as f64
            );
        }
    }
}
