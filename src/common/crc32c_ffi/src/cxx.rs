use crc_fast::{CrcAlgorithm::Crc32Iscsi, Digest};

fn checksum(data: &[u8]) -> u32 {
    crc_fast::crc32_iscsi(data)
}

fn extend(initial: u32, data: &[u8]) -> u32 {
    if data.is_empty() {
        return initial;
    }
    if initial == 0 {
        return checksum(data);
    }

    // The API accepts a finalized CRC; the digest starts from its internal state.
    // Keep this convention aligned with storage/chunk_engine/src/utils/crc32c.rs.
    let mut digest = Digest::new_with_init_state(Crc32Iscsi, (!initial) as u64);
    digest.update(data);
    digest.finalize() as u32
}

#[cxx::bridge(namespace = "hf3fs::crc32c::detail")]
mod ffi {
    extern "Rust" {
        fn checksum(data: &[u8]) -> u32;
        fn extend(initial: u32, data: &[u8]) -> u32;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn reference_extend(initial: u32, data: &[u8]) -> u32 {
        let mut crc = !initial;
        for &byte in data {
            crc ^= byte as u32;
            for _ in 0..8 {
                crc = (crc >> 1) ^ (0x82f63b78 & 0u32.wrapping_sub(crc & 1));
            }
        }
        !crc
    }

    #[test]
    fn known_vectors() {
        assert_eq!(checksum(b""), 0);
        assert_eq!(checksum(b"123456789"), 0xe3069283);
        assert_eq!(checksum(&[0; 32]), 0x8a9136aa);
        assert_eq!(checksum(&[0xff; 32]), 0x62a8ab43);
    }

    #[test]
    fn empty_input_preserves_seed() {
        for initial in [0, u32::MAX, 0x12345678, 0x80000000] {
            assert_eq!(extend(initial, &[]), initial);
        }
    }

    #[test]
    fn seeded_and_unaligned_checksums_match_reference() {
        let data: Vec<u8> = (0..65552).map(|i| (i * 37 + i / 251) as u8).collect();
        for offset in [0, 1, 3, 7, 15] {
            for size in [1, 7, 16, 63, 64, 127, 128, 255, 256, 1024, 4096, 65536] {
                let bytes = &data[offset..offset + size];
                assert_eq!(checksum(bytes), reference_extend(0, bytes));
                for initial in [0, u32::MAX, 0x12345678, 0x80000000] {
                    assert_eq!(extend(initial, bytes), reference_extend(initial, bytes));
                }
            }
        }
    }

    #[test]
    fn extension_matches_concatenation() {
        let data: Vec<u8> = (0..8193).map(|i| (i * 37 + i / 251) as u8).collect();
        for split in [0, 1, 63, 64, 127, 128, 4096, 8192, 8193] {
            let (left, right) = data.split_at(split);
            for initial in [0, u32::MAX, 0x12345678] {
                let expected = reference_extend(initial, &data);
                let first = extend(initial, left);
                assert_eq!(extend(first, right), expected);
            }
        }
    }
}
