#include <array>
#include <cstddef>
#include <cstdint>
#include <folly/hash/Checksum.h>
#include <limits>
#include <string_view>
#include <vector>

#include "common/net/MessageHeader.h"
#include "common/utils/Crc32c.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::testing {
namespace {

std::vector<uint8_t> makeCrcData(size_t length) {
  std::vector<uint8_t> data(length);
  for (size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<uint8_t>(i * 131 + i / 251);
  }
  return data;
}

TEST(TestCrc32c, StandardCheckValueAndEmptyInput) {
  constexpr std::string_view data = "123456789";
  EXPECT_EQ(crc32c::checksum(data.data(), data.size()), 0xe3069283u);
  EXPECT_EQ(crc32c::checksum(nullptr, 0), 0u);
  EXPECT_EQ(crc32c::checksum(data.data(), 0), 0u);

  for (uint32_t initial : {0u, 1u, 0x12345678u, 0x80000000u, ~0u}) {
    SCOPED_TRACE(initial);
    EXPECT_EQ(crc32c::extend(initial, nullptr, 0), initial);
    EXPECT_EQ(crc32c::extend(initial, data.data(), 0), initial);
    EXPECT_EQ(crc32c::combine(initial, 0, 0), initial);
  }
}

TEST(TestCrc32c, MatchesFollyAcrossSeedsAlignmentsAndVectorBoundaries) {
  constexpr std::array<size_t, 30> lengths = {
      0,   1,    7,    8,    15,   16,   31,   32,    63,    64,    127,   128,      255,  256,      511,
      512, 1023, 1024, 2047, 2048, 4095, 4096, 16383, 16384, 65535, 65536, 1_MB - 1, 1_MB, 1_MB + 1, 2_MB + 17};
  const auto data = makeCrcData(lengths.back() + 63);
  for (size_t offset : {0, 1, 7, 15, 31, 63}) {
    for (size_t length : lengths) {
      for (uint32_t initial : {0u, 1u, 0x12345678u, 0x80000000u, ~0u}) {
        SCOPED_TRACE(fmt::format("offset={}, length={}, initial={:#x}", offset, length, initial));
        const auto *bytes = data.data() + offset;
        // Folly exposes the unfinalized state; this API uses standard finalized CRCs.
        EXPECT_EQ(crc32c::extend(initial, bytes, length), ~folly::crc32c(bytes, length, ~initial));
        if (initial == 0) {
          EXPECT_EQ(crc32c::checksum(bytes, length), ~folly::crc32c(bytes, length));
        }
      }
    }
  }
}

TEST(TestCrc32c, IncrementalAndCombinedChecksumsMatchConcatenation) {
  const auto data = makeCrcData(2_MB + 257);
  const std::array<size_t, 9> splits = {0, 1, 7, 64, 4096, 1_MB - 1, 1_MB, 1_MB + 1, data.size()};
  for (uint32_t initial : {0u, 0x12345678u, ~0u}) {
    const auto expected = ~folly::crc32c(data.data(), data.size(), ~initial);
    for (size_t split : splits) {
      SCOPED_TRACE(fmt::format("split={}, initial={:#x}", split, initial));
      const auto first = crc32c::extend(initial, data.data(), split);
      const auto second = crc32c::checksum(data.data() + split, data.size() - split);
      EXPECT_EQ(crc32c::extend(first, data.data() + split, data.size() - split), expected);
      EXPECT_EQ(crc32c::combine(first, second, data.size() - split), expected);
      EXPECT_EQ(crc32c::combine(first, second, data.size() - split),
                folly::crc32c_combine(first, second, data.size() - split));
    }
  }
}

TEST(TestCrc32c, CombineMatchesFollyForNonemptySuffixes) {
  constexpr std::array<uint32_t, 6> checksums = {0, 1, 0x12345678u, 0x80000000u, 0xabcdef01u, ~0u};
  std::vector<size_t> lengths = {1,
                                 2,
                                 3,
                                 4,
                                 7,
                                 8,
                                 9,
                                 63,
                                 64,
                                 65,
                                 4095,
                                 4096,
                                 65535,
                                 65536,
                                 1_MB - 1,
                                 1_MB,
                                 1_MB + 1,
                                 std::numeric_limits<size_t>::max()};
  if constexpr (sizeof(size_t) > sizeof(uint32_t)) {
    // Combine consumes only CRCs and a length; no multi-GiB buffer is needed.
    for (uint64_t length : {(uint64_t{1} << 32) - 1,
                            uint64_t{1} << 32,
                            (uint64_t{1} << 32) + 1,
                            (uint64_t{1} << 40) + 3,
                            uint64_t{1} << 63}) {
      lengths.push_back(static_cast<size_t>(length));
    }
  }
  for (uint32_t first : checksums) {
    for (uint32_t second : checksums) {
      for (size_t length : lengths) {
        SCOPED_TRACE(fmt::format("first={:#x}, second={:#x}, length={}", first, second, length));
        EXPECT_EQ(crc32c::combine(first, second, length), folly::crc32c_combine(first, second, length));
      }
    }
  }
}

TEST(TestCrc32c, EmptyCombineMatchesFollyForValidEmptyChecksum) {
  for (uint32_t first : {0u, 1u, 0x12345678u, 0x80000000u, ~0u}) {
    SCOPED_TRACE(first);
    // A standard CRC32C of an empty suffix is zero, so both APIs preserve first.
    EXPECT_EQ(crc32c::combine(first, 0, 0), first);
    EXPECT_EQ(crc32c::combine(first, 0, 0), folly::crc32c_combine(first, 0, 0));

    // A nonzero CRC cannot describe an empty standard-CRC suffix. Our wrapper
    // ignores it for length zero, whereas Folly still XORs the two operands.
    constexpr uint32_t inconsistentEmptyCrc = 0x12345678u;
    EXPECT_EQ(crc32c::combine(first, inconsistentEmptyCrc, 0), first);
    EXPECT_EQ(folly::crc32c_combine(first, inconsistentEmptyCrc, 0), first ^ inconsistentEmptyCrc);
  }
}

TEST(TestCrc32c, SerdeChecksumPreservesFollyZeroInitialState) {
  const auto data = makeCrcData(1_MB + 17);
  for (size_t length : {size_t{0}, size_t{9}, data.size()}) {
    for (bool compressed : {false, true}) {
      SCOPED_TRACE(fmt::format("length={}, compressed={}", length, compressed));
      const auto expected = (folly::crc32c(data.data(), length, 0) & ~0xffu) | net::kSerdeMessageMagicNum |
                            static_cast<uint32_t>(compressed);
      EXPECT_EQ(net::Checksum::calcSerde(data.data(), length, compressed), expected);
    }
  }
}

}  // namespace
}  // namespace hf3fs::testing
