#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <numeric>
#include <vector>

#include "client/storage/blob/RotationShuffle.h"
#include "common/utils/Shuffle.h"

namespace hf3fs::storage::client::blob {
namespace {

TEST(TestShuffle, RotationSeedTable) {
  for (size_t length = 3; length <= 12; ++length) {
    SCOPED_TRACE(length);
    const auto seeds = rotationSeedsFor(length);
    ASSERT_EQ(seeds.size(), length);
    EXPECT_FALSE(shuffleSeedRotationOffset(length, 0));
    EXPECT_FALSE(shuffleSeedRotationOffset(length, UINT64_MAX));
    std::vector<uint32_t> input(length);
    std::iota(input.begin(), input.end(), 100);
    for (size_t offset = 0; offset < length; ++offset) {
      SCOPED_TRACE(offset);
      const auto seed = seeds[offset];
      ASSERT_NE(seed, 0);
      ASSERT_EQ(shuffleSeedRotationOffset(length, seed), offset);
      ASSERT_TRUE(safe_shuffle_seed(length, seed));

      auto expected = input;
      std::rotate(expected.begin(), expected.begin() + offset, expected.end());
      for (auto shuffle :
           {std_shuffle<uint32_t>, gcc10_shuffle<uint32_t>, gcc11_shuffle<uint32_t>, hf3fs_shuffle<uint32_t>}) {
        auto actual = input;
        shuffle(actual, seed);
        EXPECT_EQ(actual, expected);
      }
    }

    for (int i = 0; i < 100; ++i) {
      auto seed = randomRotationShuffleSeed(length);
      ASSERT_TRUE(seed.has_value());
      EXPECT_TRUE(shuffleSeedRotationOffset(length, *seed).has_value());
    }
  }
}

// A different seed with the same permutation would still pass RotationSeedTable
// but leave old blobs on the full-shuffle path. Pin the original mappings.
TEST(TestShuffle, HistoricalRotationSeeds) {
  constexpr uint64_t original10[] =
      {5315677, 1771218, 2577020, 3134456, 2041318, 1625750, 2062998, 2513054, 18223395, 416423};
  constexpr uint64_t original11[] =
      {31816032, 16815352, 8306029, 7862989, 23304668, 25974172, 9592721, 13018794, 39949672, 238749005, 71206871};
  EXPECT_TRUE(std::ranges::equal(rotationSeedsFor(10), original10));
  EXPECT_TRUE(std::ranges::equal(rotationSeedsFor(11), original11));
}

TEST(TestShuffle, RotationFallback) {
  // The same numeric seed can identify different rotations at different lengths.
  EXPECT_EQ(shuffleSeedRotationOffset(4, 101), 3);
  EXPECT_EQ(shuffleSeedRotationOffset(5, 101), 4);
  EXPECT_FALSE(shuffleSeedRotationOffset(10, 0));
  EXPECT_FALSE(shuffleSeedRotationOffset(10, 1));
  EXPECT_FALSE(shuffleSeedRotationOffset(11, 5315677));  // A rotation only for length 10.
  for (size_t length : {0, 1, 2, 13, 16, 65546}) {
    EXPECT_TRUE(rotationSeedsFor(length).empty());
    EXPECT_FALSE(randomRotationShuffleSeed(length));
    EXPECT_FALSE(shuffleSeedRotationOffset(length, 5315677));
  }
}

}  // namespace
}  // namespace hf3fs::storage::client::blob
