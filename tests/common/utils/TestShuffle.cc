#include <algorithm>
#include <cstdint>
#include <fstream>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <vector>

#include "common/utils/Shuffle.h"

constexpr int kReferenceSeedCount = 10000;
DEFINE_int32(test_shuffle, kReferenceSeedCount, "shuffle times");
DEFINE_string(test_dump_path, "", "3fs meta dump path");

namespace hf3fs::test {
namespace {

// Reference outputs from libstdc++ 10.5 and 11.5, independent of the build host.
TEST(TestShuffle, ReferencePermutations) {
  constexpr uint64_t seed = 6853942027173882469ULL;
  const std::vector<uint32_t> permutations[] = {{},
                                                {0},
                                                {0, 1},
                                                {4, 6, 5, 1, 8, 3, 7, 2, 0},
                                                {0, 4, 3, 1, 2, 7, 5, 6, 9, 8}};
  for (const auto &expected : permutations) {
    std::vector<uint32_t> legacy(expected.size());
    std::iota(legacy.begin(), legacy.end(), 0);
    auto modern = legacy;
    gcc10_shuffle(legacy, seed);
    gcc11_shuffle(modern, seed);
    EXPECT_EQ(legacy, expected);
    EXPECT_EQ(modern, expected);
  }
}

TEST(TestShuffle, PairingBoundary) {
  using shuffle_detail::firstPairedIndex;
  constexpr uint64_t cutoff = uint64_t{1} << 32;
  EXPECT_EQ(firstPairedIndex(cutoff - 2), 2);
  EXPECT_EQ(firstPairedIndex(cutoff - 1), 1);
  EXPECT_EQ(firstPairedIndex(cutoff), cutoff);
  EXPECT_EQ(firstPairedIndex(cutoff + 1), cutoff + 1);
}

TEST(TestShuffle, ExactRejectionThresholds) {
  // The first two mt19937_64 outputs for seed 3. In GCC 10 the bucket
  // width is 1 here, so a draw exactly at the upper limit must be rejected.
  constexpr uint64_t first = 10307413207671831467ULL;
  constexpr uint64_t second = 3611203882987592167ULL;
  using Legacy = shuffle_detail::Sampler<shuffle_detail::Version::GCC10>;
  EXPECT_EQ(Legacy(3).below(first), second);
  EXPECT_EQ(Legacy(3).below(first + 1), first);

  // first mod 4 == 3. Multiplying by 3 * 2^62 gives a low half of 2^62,
  // exactly GCC 11's rejection threshold. Equality must be accepted.
  shuffle_detail::Sampler<shuffle_detail::Version::GCC11> modern(3);
  EXPECT_EQ(modern.below(uint64_t{3} << 62), 7730559905753873600ULL);
}

TEST(TestShuffle, ReferenceSampling) {
  // std::uniform_int_distribution<uint64_t>(0, bound - 1) with the same
  // engine across calls. A large bound makes rejected draws common.
  constexpr uint64_t bound = (uint64_t{1} << 63) + 1;
  shuffle_detail::Sampler<shuffle_detail::Version::GCC10> legacy(42);
  shuffle_detail::Sampler<shuffle_detail::Version::GCC11> modern(42);
  EXPECT_EQ(legacy.below(bound), 2513787319205155662ULL);
  EXPECT_EQ(legacy.below(bound), 1735254072534978428ULL);
  EXPECT_EQ(legacy.below(100), 57);
  EXPECT_EQ(modern.below(bound), 6965080426129060203ULL);
  EXPECT_EQ(modern.below(bound), 5894024288751747412ULL);
  EXPECT_EQ(modern.below(100), 75);
}

TEST(TestShuffle, RepeatedRejection) {
  // With seed 57 the five native distribution calls below discard five
  // engine outputs in GCC 10 and six in GCC 11. The last draw checks alignment.
  constexpr uint64_t half = uint64_t{1} << 63;
  shuffle_detail::Sampler<shuffle_detail::Version::GCC10> legacy(57);
  shuffle_detail::Sampler<shuffle_detail::Version::GCC11> modern(57);
  EXPECT_EQ(legacy.below(half), 7389266008290193657ULL);
  EXPECT_EQ(legacy.below(half + 1), 3449140773466667740ULL);
  EXPECT_EQ(legacy.below(half + 1), 6065641826376892026ULL);
  EXPECT_EQ(legacy.below(UINT64_MAX), 16410854378025885036ULL);
  EXPECT_EQ(legacy.below(100), 47);
  EXPECT_EQ(modern.below(half), 6321104574690193643ULL);
  EXPECT_EQ(modern.below(half + 1), 3694633004145096828ULL);
  EXPECT_EQ(modern.below(half + 1), 8205427189012942518ULL);
  EXPECT_EQ(modern.below(UINT64_MAX), 8819490281471808813ULL);
  EXPECT_EQ(modern.below(100), 37);
}

TEST(TestShuffle, VersionedPermutations) {
  // Fold the indices in order to store compact, endian-independent reference
  // results from std::shuffle with mt19937_64(seed) in libstdc++ 10.5 and 11.5.
  auto digest = [](const std::vector<uint32_t> &values) {
    uint64_t hash = 14695981039346656037ULL;
    for (auto index : values) hash = (hash ^ index) * 1099511628211ULL;
    return hash;
  };
  auto check = [&](size_t length, uint64_t seed, uint64_t expected10, uint64_t expected11) {
    SCOPED_TRACE(length);
    std::vector<uint32_t> values(length);
    std::iota(values.begin(), values.end(), 0);
    gcc10_shuffle(values, seed);
    EXPECT_EQ(digest(values), expected10);
    std::iota(values.begin(), values.end(), 0);
    gcc11_shuffle(values, seed);
    EXPECT_EQ(digest(values), expected11);

    // Unlike rotation seeds, these inputs detect a miswired build option.
    std::iota(values.begin(), values.end(), 0);
    hf3fs_shuffle(values, seed);
#if defined(USE_GCC10_SHUFFLE) || (defined(USE_STD_SHUFFLE) && _GLIBCXX_RELEASE == 10)
    EXPECT_EQ(digest(values), expected10);
#else
    EXPECT_EQ(digest(values), expected11);
#endif
  };
  check(200, 6853942027173882469ULL, 0x8325ce6996056dc3ULL, 0x19102abe043a38cbULL);
  check(32767, 42, 0x3c555fb547ebf046ULL, 0xf7c8610136dd6ebcULL);
  check(32768, 42, 0x0392e0b22300126fULL, 0x642e9d7033cc2c0dULL);
  check(65535, 42, 0xa4cb797d3f094aaeULL, 0x17428fd54061d0aaULL);
  check(65536, 42, 0x29e462642af796a3ULL, 0x532630772f8b1a63ULL);
  // The final combined bound exceeds 32 bits for both lengths.
  check(65537, 0, 0xe002aea3e528af77ULL, 0x63bf3afd71467f0dULL);
  check(131072, UINT64_MAX, 0x7a1e796585465df1ULL, 0x3b36fa196fbbae53ULL);
}

TEST(TestShuffle, Basic) {
  // A small length does not guarantee that a seed is safe. Check against the
  // host library directly, including in release builds where DFATAL only logs.
  std::mt19937_64 seeds(42);
  for (int i = 0; i < FLAGS_test_shuffle; i++) {
    const auto seed = seeds();
    const uint32_t length = i % 257;
    std::vector<uint64_t> native(length);
    std::iota(native.begin(), native.end(), uint64_t{1} << 32);
    auto legacy = native;
    auto modern = native;
    std::shuffle(native.begin(), native.end(), std::mt19937_64(seed));
    gcc10_shuffle(legacy, seed);
    gcc11_shuffle(modern, seed);
    // Both native reference releases agree on the first 10,000 inputs.
    if (i < kReferenceSeedCount) {
      ASSERT_EQ(native, legacy) << "seed " << seed << " length " << length;
      ASSERT_EQ(native, modern) << "seed " << seed << " length " << length;
    } else {
      ASSERT_EQ(native, _GLIBCXX_RELEASE == 10 ? legacy : modern) << "seed " << seed << " length " << length;
    }
    ASSERT_EQ(safe_shuffle_seed(length, seed), legacy == modern) << "seed " << seed << " length " << length;
  }
}

TEST(TestShuffle, LargeSeedSafety) {
  EXPECT_TRUE(safe_shuffle_seed(10000, 42));
  EXPECT_FALSE(safe_shuffle_seed(10000, 14115080471380950768ULL));
}

TEST(TestShuffle, KnownUnsafeSeed) {
  // we know some seed is not safe
  std::vector<uint64_t> unsafeSeeds = {6853942027173882469ull,
                                       12595889032228965821ull,
                                       8619779154399616190ull,
                                       12360005796445515182ull,
                                       14687818431154681368ull,
                                       17026414701752999916ull,
                                       12928634241705049562ull,
                                       5961001693986322440ull,
                                       8264875872430788387ull,
                                       8715369310580772031ull,
                                       17199606764515290853ull,
                                       15088078859152357184ull,
                                       13543500868882399137ull,
                                       472380080658457497ull};
  for (auto seed : unsafeSeeds) {
    ASSERT_FALSE(safe_shuffle_seed(200, seed)) << "seed " << seed;
    std::vector<uint32_t> reference(200);
    std::iota(reference.begin(), reference.end(), 0);
    auto actual = reference;
    std::shuffle(reference.begin(), reference.end(), std::mt19937_64(seed));
    if constexpr (_GLIBCXX_RELEASE == 10) {
      gcc10_shuffle(actual, seed);
    } else {
      gcc11_shuffle(actual, seed);
    }
    ASSERT_EQ(actual, reference) << "seed " << seed;
  }
}

TEST(TestShuffle, CheckDump) {
  if (FLAGS_test_dump_path.empty()) {
    GTEST_SKIP();
  }

  std::ifstream file(FLAGS_test_dump_path);
  ASSERT_TRUE(file.is_open()) << "failed to open: " << FLAGS_test_dump_path;

  std::string line;
  std::getline(file, line);  // skip header

  std::cerr << "id,seed,size,match_gcc10,match_gcc11" << std::endl;

  uint64_t total = 0;
  uint64_t mismatch_g10 = 0, mismatch_g11 = 0, mismatch_both = 0;

  while (std::getline(file, line)) {
    std::istringstream iss(line);
    std::string id_str, seed_str, size_str;

    std::getline(iss, id_str, ',');
    std::getline(iss, seed_str, ',');
    std::getline(iss, size_str, ',');

    uint64_t id = std::stoull(id_str, nullptr, 16);
    uint64_t seed = std::stoull(seed_str);
    uint64_t size = std::stoull(size_str);

    std::vector<uint64_t> vec_std(size), vec_g10(size), vec_g11(size);
    std::iota(vec_std.begin(), vec_std.end(), 0);
    std::iota(vec_g10.begin(), vec_g10.end(), 0);
    std::iota(vec_g11.begin(), vec_g11.end(), 0);

    std_shuffle(vec_std, seed);
    gcc10_shuffle(vec_g10, seed);
    gcc11_shuffle(vec_g11, seed);

    bool match_g10 = (vec_std == vec_g10);
    bool match_g11 = (vec_std == vec_g11);

    if (!match_g10 || !match_g11) {
      std::cerr << std::hex << id << std::dec << "," << seed << "," << size << "," << (match_g10 ? "true" : "false")
                << "," << (match_g11 ? "true" : "false") << std::endl;
    }

    if (!match_g10 && !match_g11) {
      mismatch_both++;
    } else if (!match_g10) {
      mismatch_g10++;
    } else if (!match_g11) {
      mismatch_g11++;
    }

    total++;
    if (total % 10000 == 0) {
      std::cout << "Progress: " << total << ", g++10_only_mismatch: " << mismatch_g10
                << ", g++11_only_mismatch: " << mismatch_g11 << ", both_mismatch: " << mismatch_both << std::endl;
    }
  }

  std::cout << "Done. Total: " << total << ", g++10_only_mismatch: " << mismatch_g10
            << ", g++11_only_mismatch: " << mismatch_g11 << ", both_mismatch: " << mismatch_both << std::endl;
  EXPECT_GT(total, 0);
  EXPECT_EQ(mismatch_both, 0);
  EXPECT_EQ(_GLIBCXX_RELEASE == 10 ? mismatch_g10 : mismatch_g11, 0);
}

}  // namespace
}  // namespace hf3fs::test
