#include <gtest/gtest.h>

#include "client/kvcache/FragmentLayout.h"
#include "client/storage/gdr/Kernel.h"
#include "fbs/storage/Common.h"

namespace hf3fs::gdr {
namespace {

// Cross-check the wire/storage CRC convention independently of a GPU driver.
// In particular each tile restarts at ~0, while only valid data enters BlobMeta.
TEST(GdrAlgorithms, CombinedTilesAndPadding) {
  using storage::ChecksumInfo;
  using storage::ChecksumType;
  constexpr CrcTable table;
  for (auto k : {2u, 3u, 4u, 10u, 17u, 254u}) {
    for (auto length :
         {1u,     3u,     4u,     5u,     9u,     10u,    11u,     17u,     511u,    1025u,    4099u,
          16383u, 16384u, 16385u, 32769u, 65536u, 65537u, 114688u, 450560u, 645120u, 5913968u, 9007267u}) {
      SCOPED_TRACE(fmt::format("k={} length={}", k, length));
      kvcache::detail::FragmentLayout layout(length, k, 2, true);
      const auto size = static_cast<uint32_t>(layout.fragmentLen);
      std::vector<uint8_t> data(size * k + 1);
      auto ptr = data.data() + 1;
      for (unsigned i = 0; i < length; ++i) ptr[i] = i + i / 97 + length;
      ChecksumInfo logical, padded;
      for (unsigned i = 0; i < k; ++i) {
        auto valid = i < layout.direct ? size : i == layout.direct ? uint32_t(layout.tail()) : 0;
        auto part = ptr + i * size;
        ChecksumInfo crc{ChecksumType::CRC32C, ~0u};
        for (unsigned pos = 0; pos < valid; pos += kTile) {
          auto n = std::min(kTile, valid - pos);
          auto tile = table.extend(~0u, part + pos, n);
          ASSERT_TRUE(crc.combine(ChecksumInfo{ChecksumType::CRC32C, tile}, n));
        }
        if (valid) ASSERT_TRUE(logical.combine(crc, valid));
        crc.value = ~crc32c::extend(~crc.value, part + valid, size - valid);
        ASSERT_TRUE(padded.combine(crc, size));
      }
      EXPECT_EQ(logical, ChecksumInfo::create(ChecksumType::CRC32C, ptr, length));
      EXPECT_EQ(padded, ChecksumInfo::create(ChecksumType::CRC32C, ptr, k * size));
    }
  }
}

}  // namespace
}  // namespace hf3fs::gdr
