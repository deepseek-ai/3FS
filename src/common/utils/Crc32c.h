#pragma once

#include <cstddef>
#include <cstdint>

namespace hf3fs::crc32c {

// These functions use standard, finalized CRC32C values (the empty checksum is 0).
// To preserve folly's unfinalized CRC state, use ~extend(~rawSeed, data, size).
// A null data pointer is allowed when size is zero.
uint32_t checksum(const void *data, size_t size) noexcept;

uint32_t extend(uint32_t initial, const void *data, size_t size) noexcept;

// Combine CRC(A) and CRC(B), where len2 is the byte length of B.
// A zero-length suffix leaves crc1 unchanged, regardless of crc2.
uint32_t combine(uint32_t crc1, uint32_t crc2, size_t len2) noexcept;

}  // namespace hf3fs::crc32c
