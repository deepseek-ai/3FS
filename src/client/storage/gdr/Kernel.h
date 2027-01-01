#pragma once

#include <stdint.h>

#ifdef __CUDACC__
#define GDR_DEVICE __host__ __device__
#else
#define GDR_DEVICE
#endif

namespace hf3fs::gdr {

// Passed by value in the kernel launch, within the 4 KiB parameter limit.
constexpr unsigned kThreads = 256;
constexpr unsigned kLaneBytes = 64;
constexpr unsigned kTile = kThreads * kLaneBytes;
constexpr unsigned kMaxRanges = 128;
constexpr unsigned kMaxParts = 16384;
constexpr unsigned kMaxInputs = 256;

struct Range {
  const uint8_t *data;
  uint32_t size;
  uint32_t firstBlock;
};

struct Batch {
  Range ranges[kMaxRanges];
  unsigned count;
};

struct Equation {
  const uint8_t *inputs[kMaxInputs];
  uint8_t coefficients[kMaxInputs];
  unsigned count;
};

static_assert(sizeof(Batch) == 2056 && sizeof(Equation) == 2312, "CUDA launch parameter ABI");

// Reflected Castagnoli polynomial. The storage checksum is a raw CRC register,
// seeded with ~0, without a final XOR. Each tile is combined like a storage chunk.
struct CrcTable {
  uint32_t bytes[256]{};
  uint32_t shifts[9][32]{};

  constexpr CrcTable() {
    for (unsigned i = 0; i < 256; ++i) {
      auto c = i;
      for (int b = 0; b < 8; ++b) c = (c >> 1) ^ ((c & 1) ? 0x82f63b78u : 0);
      bytes[i] = c;
    }
    for (unsigned i = 0; i < 32; ++i) {
      auto c = 1u << i;
      for (unsigned j = 0; j < kLaneBytes; ++j) c = bytes[c & 255] ^ (c >> 8);
      shifts[0][i] = c;
    }
    for (unsigned p = 1; p < 9; ++p) {
      for (unsigned i = 0; i < 32; ++i) shifts[p][i] = shift(shifts[p - 1][i], p - 1);
    }
  }

  GDR_DEVICE constexpr uint32_t shift(uint32_t crc, unsigned power) const {
    uint32_t out = 0;
    for (unsigned i = 0; i < 32; ++i) {
      if (crc & (1u << i)) out ^= shifts[power][i];
    }
    return out;
  }

  // Merge the complete subtrees left by an irregular final tile.
  GDR_DEVICE uint32_t finish(const uint32_t *tree, const uint8_t *data, unsigned size) const {
    auto crc = tree[0];
    unsigned used = 0;
    for (int p = 8; p >= 0; --p) {
      if ((size / kLaneBytes) & (1u << p)) {
        if (used) crc = shift(crc, p) ^ tree[used];
        used += 1u << p;
      }
    }
    return extend(crc, data + used * kLaneBytes, size % kLaneBytes);
  }

  GDR_DEVICE uint32_t extend(uint32_t crc, const uint8_t *data, unsigned n) const {
    for (unsigned i = 0; i < n; ++i) crc = bytes[(crc ^ data[i]) & 255] ^ (crc >> 8);
    return crc;
  }
};

// GF(2^8) with ISA-L's x^8 + x^4 + x^3 + x^2 + 1.
GDR_DEVICE inline uint8_t multiply(uint8_t x, uint8_t coefficient) {
  if (coefficient == 1) return x;
  uint8_t product = 0;
  while (coefficient) {
    if (coefficient & 1) product ^= x;
    coefficient >>= 1;
    x = uint8_t((x << 1) ^ ((x & 0x80) ? 0x1d : 0));
  }
  return product;
}

}  // namespace hf3fs::gdr

#undef GDR_DEVICE
