#include "Crc32c.h"

#include <folly/hash/Checksum.h>

#include "crc32c_ffi/src/cxx.rs.h"

namespace hf3fs::crc32c {

uint32_t checksum(const void *data, size_t size) noexcept {
  if (size == 0) {
    return 0;
  }
  return detail::checksum(rust::Slice<const uint8_t>(static_cast<const uint8_t *>(data), size));
}

uint32_t extend(uint32_t initial, const void *data, size_t size) noexcept {
  if (size == 0) {
    return initial;
  }
  return detail::extend(initial, rust::Slice<const uint8_t>(static_cast<const uint8_t *>(data), size));
}

uint32_t combine(uint32_t crc1, uint32_t crc2, size_t len2) noexcept {
  // crc-fast 1.10 rebuilds GF(2) matrices per call. Folly uses precomputed powers
  // and hardware acceleration, which matters when combining many fragments.
  return len2 == 0 ? crc1 : folly::crc32c_combine(crc1, crc2, len2);
}

}  // namespace hf3fs::crc32c
