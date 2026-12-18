#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <folly/Random.h>
#include <folly/logging/xlog.h>
#include <glog/logging.h>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <vector>

#include "common/utils/Int128.h"

namespace hf3fs {

#if defined __UINT64_TYPE__ && defined __UINT32_TYPE__ && __SIZEOF_INT128__
#else
static_assert(false);
#endif

#if (defined(USE_STD_SHUFFLE) + defined(USE_GCC10_SHUFFLE) + defined(USE_GCC11_SHUFFLE)) > 1
#error "multiple shuffle method defined"
#endif

#if defined(USE_STD_SHUFFLE)
__attribute__((used)) inline constexpr char HF3FS_SHUFFLE_METHOD[] = "HF3FS_SHUFFLE_METHOD=STD_SHUFFLE";
#elif defined(USE_GCC10_SHUFFLE)
__attribute__((used)) inline constexpr char HF3FS_SHUFFLE_METHOD[] = "HF3FS_SHUFFLE_METHOD=GCC10_SHUFFLE";
#elif defined(USE_GCC11_SHUFFLE)
__attribute__((used)) inline constexpr char HF3FS_SHUFFLE_METHOD[] = "HF3FS_SHUFFLE_METHOD=GCC11_SHUFFLE";
#else
#error "shuffle method not defined"
#endif

// 3FS persists a seed in metadata and reconstructs chain placement on read.
// Given the same input and seed, each mode must reproduce the exact permutation
// of std::shuffle with std::mt19937_64(seed) in the corresponding libstdc++
// release (GCC 10 or GCC 11). C++ does not guarantee this across releases.
// Both the mapping of random bits to indices and the order in which we consume
// them, including retries, are part of the on-disk layout contract.
namespace shuffle_detail {

enum class Version { GCC10, GCC11 };

template <Version V>
class Sampler {
 public:
  explicit Sampler(uint64_t seed)
      : engine_(seed) {}

  // Draw from [0, bound). Every shuffle step has at least two choices.
  uint64_t below(uint64_t bound) {
    assert(bound >= 2);
    if constexpr (V == Version::GCC10) {
      // GCC 10 partitions the accepted prefix into equal buckets. Its width
      // calculation uses 2^64 - 1 even when bound divides 2^64 exactly.
      const auto width = std::numeric_limits<uint64_t>::max() / bound;
      const auto limit = width * bound;
      for (;;) {
        const auto bits = engine_();
        if (bits < limit) return bits / width;
      }
    } else {
      // GCC 11 uses Lemire's multiply-high method (https://arxiv.org/abs/1805.10941).
      // Reject low halves below 2^64 mod bound. This remainder is always
      // smaller than bound, so most draws need no division.
      for (;;) {
        const uint128_t scaled = uint128_t{engine_()} * bound;
        const auto fraction = static_cast<uint64_t>(scaled);
        if (fraction >= bound || fraction >= (uint64_t{0} - bound) % bound) {
          return static_cast<uint64_t>(scaled >> 64);
        }
      }
    }
  }

 private:
  std::mt19937_64 engine_;
};

// Both releases pair forward Fisher-Yates steps only when length squared
// fits in 64 bits. Returning length means all steps are sampled separately.
constexpr uint64_t firstPairedIndex(uint64_t length) {
  if (length < 2 || length > std::numeric_limits<uint32_t>::max()) return length;
  // Pairs end at the last element, leaving step 1 alone for even lengths.
  return length % 2 == 0 ? 2 : 1;
}

template <Version V, typename T>
void permute(std::vector<T> &values, uint64_t seed) {
  const uint64_t length = values.size();
  if (length < 2) return;

  Sampler<V> sampler(seed);
  auto exchange = [&](uint64_t index, uint64_t target) {
    std::iter_swap(values.begin() + index, values.begin() + target);
  };

  const auto paired = firstPairedIndex(length);
  for (uint64_t index = 1; index < paired; ++index) {
    exchange(index, sampler.below(index + 1));
  }

  // For steps k and k+1, decode one draw in radix k+2. The quotient selects
  // the first partner and the remainder selects the second, in that order.
  for (uint64_t k = paired; k < length; k += 2) {
    const auto radix = k + 2;
    const auto draw = sampler.below((k + 1) * radix);
    exchange(k, draw / radix);
    exchange(k + 1, draw % radix);
  }
}

}  // namespace shuffle_detail

template <typename T>
void gcc11_shuffle(std::vector<T> &vec, uint64_t mt19937_64_seed) {
  shuffle_detail::permute<shuffle_detail::Version::GCC11>(vec, mt19937_64_seed);
}

template <typename T>
void gcc10_shuffle(std::vector<T> &vec, uint64_t mt19937_64_seed) {
  shuffle_detail::permute<shuffle_detail::Version::GCC10>(vec, mt19937_64_seed);
}

template <typename T>
void std_shuffle(std::vector<T> &vec, uint64_t mt19937_64_seed) {
  std::mt19937_64 gen(mt19937_64_seed);
  std::shuffle(vec.begin(), vec.end(), gen);
}

template <typename T>
void hf3fs_shuffle(std::vector<T> &vec, uint64_t mt19937_64_seed) {
#if defined(USE_STD_SHUFFLE)
  std_shuffle(vec, mt19937_64_seed);
#elif defined(USE_GCC10_SHUFFLE)
  gcc10_shuffle(vec, mt19937_64_seed);
#elif defined(USE_GCC11_SHUFFLE)
  gcc11_shuffle(vec, mt19937_64_seed);
#else
#error "shuffle method not defined"
#endif
}

inline bool safe_shuffle_seed(uint32_t vec_len, uint64_t mt19937_64_seed) {
  std::vector<uint32_t> vec1(vec_len);
  std::iota(vec1.begin(), vec1.end(), 0);
  std::vector<uint32_t> vec2 = vec1;
  std::vector<uint32_t> vec3 = vec1;
  assert(vec1 == vec2 && vec1 == vec3);

  std_shuffle(vec1, mt19937_64_seed);
  gcc11_shuffle(vec2, mt19937_64_seed);
  gcc10_shuffle(vec3, mt19937_64_seed);

#if defined(__GLIBCXX__) && defined(_GLIBCXX_RELEASE)
#if (_GLIBCXX_RELEASE >= 11)
  XLOGF_IF(DFATAL, vec1 != vec2, "vector length {}, shuffle seed {}", vec_len, mt19937_64_seed);
#elif (_GLIBCXX_RELEASE >= 10)
  XLOGF_IF(DFATAL, vec1 != vec3, "vector length {}, shuffle seed {}", vec_len, mt19937_64_seed);
#else
#error "g++ version < 10"
#endif
#else
#error "not libcxx"
#endif

  return vec1 == vec2 && vec1 == vec3;
}

inline std::optional<uint64_t> find_safe_seed(uint32_t vec_len) {
  for (size_t i = 0; i < 1000; i++) {
    auto seed = folly::Random::rand64();
    if (safe_shuffle_seed(vec_len, seed)) {
      return seed;
    }
  }
  // probability should be very low
  XLOGF(DFATAL, "can't find safe shuffle seed for vec size {}", vec_len);
  return std::nullopt;
}

}  // namespace hf3fs
