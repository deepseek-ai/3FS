#include <array>
#include <cstddef>
#include <cstdint>
#include <folly/hash/Checksum.h>
#include <string_view>
#include <vector>

#include "fbs/storage/Common.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

std::vector<uint8_t> makeChecksumData(size_t length) {
  std::vector<uint8_t> data(length);
  for (size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<uint8_t>(i * 131 + i / 251);
  }
  return data;
}

TEST(TestChecksumInfo, PreservesUnfinalizedStoredValues) {
  constexpr std::string_view data = "123456789";
  const auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, data);
  EXPECT_EQ(checksum.type, ChecksumType::CRC32C);
  EXPECT_EQ(checksum.value, ~0xe3069283u);
  EXPECT_EQ(ChecksumInfo::create(ChecksumType::CRC32C, static_cast<const uint8_t *>(nullptr), 0).value, ~0u);
  EXPECT_EQ(ChecksumInfo::create(ChecksumType::CRC32C, std::string_view{}).value, ~0u);
  EXPECT_EQ(ChecksumInfo::create(ChecksumType::NONE, data), (ChecksumInfo{ChecksumType::NONE, 0}));
}

TEST(TestChecksumInfo, PreservesInitialStateAcrossIteratorBoundaries) {
  const std::array<size_t, 6> lengths = {0,
                                         1,
                                         ChecksumInfo::kChunkSize - 1,
                                         ChecksumInfo::kChunkSize,
                                         ChecksumInfo::kChunkSize + 1,
                                         2 * ChecksumInfo::kChunkSize + 17};
  const auto data = makeChecksumData(lengths.back() + 3);
  const auto *bytes = data.data() + 3;
  for (size_t length : lengths) {
    for (uint32_t initial : {0u, 1u, 0x12345678u, 0x80000000u, ~0u}) {
      SCOPED_TRACE(fmt::format("length={}, initial={:#x}", length, initial));
      ChecksumInfo::MemoryDataIterator iter(bytes, length);
      const auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, &iter, length, initial);
      EXPECT_EQ(checksum.type, ChecksumType::CRC32C);
      EXPECT_EQ(checksum.value, folly::crc32c(bytes, length, initial));
    }
  }
}

TEST(TestChecksumInfo, CombinesUnfinalizedValuesWithoutChangingStoredConvention) {
  const auto data = makeChecksumData(2 * ChecksumInfo::kChunkSize + 17);
  const std::array<size_t, 6> splits =
      {0, 1, ChecksumInfo::kChunkSize - 1, ChecksumInfo::kChunkSize, ChecksumInfo::kChunkSize + 1, data.size()};
  for (uint32_t initial : {0u, 0x12345678u, ~0u}) {
    for (size_t split : splits) {
      SCOPED_TRACE(fmt::format("split={}, initial={:#x}", split, initial));
      ChecksumInfo::MemoryDataIterator firstIter(data.data(), split);
      auto combined = ChecksumInfo::create(ChecksumType::CRC32C, &firstIter, split, initial);
      const auto second = ChecksumInfo::create(ChecksumType::CRC32C, data.data() + split, data.size() - split);
      // The old implementation skipped an empty suffix; otherwise it passed
      // the complemented first CRC and the raw second CRC to Folly's combine.
      const auto legacy = split == data.size()
                              ? combined.value
                              : folly::crc32c_combine(~combined.value, second.value, data.size() - split);
      ASSERT_OK(combined.combine(second, data.size() - split));
      EXPECT_EQ(combined.type, ChecksumType::CRC32C);
      EXPECT_EQ(combined.value, legacy);
      EXPECT_EQ(combined.value, folly::crc32c(data.data(), data.size(), initial));
    }
  }
}

}  // namespace
}  // namespace hf3fs::storage::test
