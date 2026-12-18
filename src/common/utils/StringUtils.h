#pragma once

#include <boost/algorithm/hex.hpp>
#include <boost/algorithm/string.hpp>
#include <concepts>
#include <cstdint>
#include <fmt/format.h>
#include <iterator>
#include <span>
#include <string>

#include "Result.h"
#include "String.h"
#include "common/utils/MagicEnum.hpp"

namespace hf3fs {
template <typename T>
  requires(std::is_enum_v<T>)
inline String toString(T t) {
  return String(magic_enum::enum_name(t));
}

template <typename T>
  requires(std::is_enum_v<T>)
inline std::string_view toStringView(T t) {
  return magic_enum::enum_name(t);
}

enum class HexCase : bool { kUpper, kLower };

namespace detail {
// "0123456789ABCDEF" or "0123456789abcdef"
const char *hexDigits(HexCase hexCase);
}  // namespace detail

// Hex encoding of a byte sequence, two digits per byte.
// Table based: this runs per row in parquet dumps, where fmt per byte is too slow.
template <typename Bytes>
  requires requires(const Bytes &bytes) {
    std::begin(bytes);
    std::end(bytes);
    requires sizeof(*std::begin(bytes)) == 1;
  }
inline void appendHexString(std::string &out, const Bytes &bytes, HexCase hexCase = HexCase::kUpper) {
  const auto *digits = detail::hexDigits(hexCase);
  const auto begin = out.size();
  out.resize(begin + 2 * size_t(std::distance(std::begin(bytes), std::end(bytes))));
  char *o = out.data() + begin;
  for (auto c : bytes) {
    const auto byte = uint8_t(c);
    *o++ = digits[byte >> 4];
    *o++ = digits[byte & 0xF];
  }
}

// Hex encoding of an unsigned integer, fixed width (2 digits per byte, most significant
// first, zero padded, no "0x" prefix): uint64_t{0xabc} -> "0000000000000ABC".
template <std::unsigned_integral T>
inline void appendHexString(std::string &out, T value, HexCase hexCase = HexCase::kUpper) {
  const auto *digits = detail::hexDigits(hexCase);
  constexpr size_t kWidth = 2 * sizeof(T);
  const auto begin = out.size();
  out.resize(begin + kWidth);
  for (size_t i = kWidth; i-- > 0; value >>= 4) out[begin + i] = digits[value & 0xF];
}

template <typename T>
  requires requires(std::string &out, const T &v, HexCase hexCase) { appendHexString(out, v, hexCase); }
inline std::string toHexString(const T &value, HexCase hexCase = HexCase::kUpper) {
  std::string out;
  appendHexString(out, value, hexCase);
  return out;
}

String fromHexString(std::string_view c);

auto splitAndTransform(std::string_view src, auto &&delimiterPredicte, auto &&transform) {
  using RetType = std::decay_t<decltype(transform(src))>;
  std::vector<std::string_view> slices;
  boost::split(slices, src, std::forward<decltype(delimiterPredicte)>(delimiterPredicte));
  std::vector<RetType> result;
  result.reserve(slices.size());
  for (auto slice : slices) {
    if (!slice.empty()) {
      result.push_back(transform(slice));
    }
  }
  return result;
}

template <typename T>
using StringMap = std::map<String, T, std::less<>>;

// return empty string if prefix is all of \xff
String getPrefixEnd(String prefix);

void encodeOrderPreservedString(String &buf, std::string_view key, bool mayContainNull);
Result<std::string_view> decodeOrderPreservedString(std::string_view key, String &result, bool mayContainNull);

String encodeOrderPreservedStrings(std::span<const String> keys, bool mayContainNull);
String encodeOrderPreservedStrings(std::initializer_list<std::string_view> keys, bool mayContainNull);
Result<std::vector<String>> decodeOrderPreservedStrings(std::string_view key, bool mayContainNull);
Result<Void> decodeOrderPreservedStrings(std::string_view key, bool mayContainNull, std::span<String> result);

}  // namespace hf3fs
