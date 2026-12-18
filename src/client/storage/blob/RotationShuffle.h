#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <folly/Random.h>
#include <optional>
#include <span>

namespace hf3fs::storage::client::blob {

// A table is keyed by its size (data + parity fragments). Entry i is a
// persisted shuffle seed that rotates the chain order left by i positions
// under std::shuffle and both supported libstdc++ compatibility modes.
// Choosing i uniformly balances each fragment across chains, but parity
// fragments stay adjacent in the cyclic order. Keep old seeds readable.

// For lengths 3–9 and 12, scan positive seeds in order and keep the first
// match per offset shared by libstdc++ 10.5 and 11.5. Lengths 10 and 11
// retain the original mappings.
inline constexpr std::array<uint64_t, 3> kRotationSeeds3 = {2, 12, 1};
inline constexpr std::array<uint64_t, 4> kRotationSeeds4 = {7, 12, 15, 101};
inline constexpr std::array<uint64_t, 5> kRotationSeeds5 = {32, 28, 23, 195, 101};
inline constexpr std::array<uint64_t, 6> kRotationSeeds6 = {134, 1047, 309, 45, 2202, 1457};
inline constexpr std::array<uint64_t, 7> kRotationSeeds7 = {1489, 6701, 1947, 3684, 1021, 911, 2950};
inline constexpr std::array<uint64_t, 8> kRotationSeeds8 = {3366, 43879, 21079, 23608, 144944, 39680, 7189, 13373};
inline constexpr std::array<uint64_t, 9> kRotationSeeds9 =
    {178051, 380529, 506478, 169031, 177820, 170911, 381335, 421430, 27401};

// 8+2
inline constexpr std::array<uint64_t, 10> kRotationSeeds10 =
    {5315677, 1771218, 2577020, 3134456, 2041318, 1625750, 2062998, 2513054, 18223395, 416423};
// 8+3
inline constexpr std::array<uint64_t, 11> kRotationSeeds11 =
    {31816032, 16815352, 8306029, 7862989, 23304668, 25974172, 9592721, 13018794, 39949672, 238749005, 71206871};

// 8+4, 10+2
inline constexpr std::array<uint64_t, 12> kRotationSeeds12 = {261387771,
                                                              426593610,
                                                              456000031,
                                                              391925499,
                                                              53541249,
                                                              86657304,
                                                              70203452,
                                                              326580193,
                                                              85763981,
                                                              48811035,
                                                              113103319,
                                                              723466768};

// Index by total chain count, then by left rotation offset.
inline constexpr std::array<std::span<const uint64_t>, 13> kRotationSeedTables = {{
    {},
    {},
    {},
    kRotationSeeds3,
    kRotationSeeds4,
    kRotationSeeds5,
    kRotationSeeds6,
    kRotationSeeds7,
    kRotationSeeds8,
    kRotationSeeds9,
    kRotationSeeds10,
    kRotationSeeds11,
    kRotationSeeds12,
}};

static_assert([] {
  for (size_t n = 3; n < kRotationSeedTables.size(); ++n) {
    const auto seeds = kRotationSeedTables[n];
    if (seeds.size() != n || std::find(seeds.begin(), seeds.end(), 0) != seeds.end()) return false;
  }
  return true;
}());

inline constexpr std::span<const uint64_t> rotationSeedsFor(size_t chainCount) {
  if (chainCount >= kRotationSeedTables.size()) return {};
  return kRotationSeedTables[chainCount];
}

inline std::optional<size_t> shuffleSeedRotationOffset(size_t chainCount, uint64_t seed) {
  if (seed == 0) return std::nullopt;
  const auto seeds = rotationSeedsFor(chainCount);
  const auto it = std::find(seeds.begin(), seeds.end(), seed);
  if (it == seeds.end()) return std::nullopt;
  return it - seeds.begin();
}

inline std::optional<uint64_t> randomRotationShuffleSeed(size_t chainCount) {
  const auto seeds = rotationSeedsFor(chainCount);
  if (seeds.empty()) return std::nullopt;
  return seeds[folly::Random::rand32(seeds.size())];
}

}  // namespace hf3fs::storage::client::blob
