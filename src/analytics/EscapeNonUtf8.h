#pragma once

#include <arrow/util/utf8.h>
#include <cstdint>
#include <fmt/format.h>
#include <string>
#include <string_view>

namespace hf3fs::analytics {

// prefix marking a string rewritten by escapeNonUtf8()
inline constexpr std::string_view kNonUtf8Prefix = "<nonutf8>";

// Parquet/Arrow enforce strict UTF-8 on string columns, but entry names, symlink targets
// etc. are arbitrary bytes. Strings failing arrow's validation (the exact check parquet
// applies) are rewritten to
//
//   "<nonutf8>" + original bytes, with invalid bytes as \xNN and literal '\' doubled
//
// Everything else is stored verbatim, except the pathological valid string that itself
// starts with "<nonutf8>": it gets the same rewrite so the mapping stays injective and
// the original bytes can always be recovered, see unescapeNonUtf8().
inline std::string escapeNonUtf8(std::string str) {
  [[maybe_unused]] static const bool initialized = [] {
    arrow::util::InitializeUTF8();
    return true;
  }();

  if (arrow::util::ValidateUTF8(str) && !std::string_view(str).starts_with(kNonUtf8Prefix)) {
    return str;
  }

  std::string out;
  out.reserve(kNonUtf8Prefix.size() + str.size() + 8);
  out += kNonUtf8Prefix;

  const auto *bytes = reinterpret_cast<const unsigned char *>(str.data());
  const size_t size = str.size();
  size_t pos = 0;
  while (pos < size) {
    const unsigned char lead = bytes[pos];
    size_t len;
    uint32_t codepoint, minCodepoint;
    if (lead == '\\') {
      out += "\\\\";
      pos++;
      continue;
    } else if (lead < 0x80) {  // ascii
      out += char(lead);
      pos++;
      continue;
    } else if ((lead & 0xe0) == 0xc0) {
      len = 2, codepoint = lead & 0x1f, minCodepoint = 0x80;
    } else if ((lead & 0xf0) == 0xe0) {
      len = 3, codepoint = lead & 0x0f, minCodepoint = 0x800;
    } else if ((lead & 0xf8) == 0xf0) {
      len = 4, codepoint = lead & 0x07, minCodepoint = 0x10000;
    } else {  // dangling continuation byte (0b10xxxxxx) or invalid lead (0xf8..0xff)
      out += fmt::format("\\x{:02x}", lead);
      pos++;
      continue;
    }
    bool valid = pos + len <= size;
    for (size_t i = 1; valid && i < len; i++) {
      valid = (bytes[pos + i] & 0xc0) == 0x80;
      codepoint = (codepoint << 6) | (bytes[pos + i] & 0x3f);
    }
    valid = valid && codepoint >= minCodepoint                 // overlong encoding
            && codepoint <= 0x10ffff                           // beyond unicode range
            && !(codepoint >= 0xd800 && codepoint <= 0xdfff);  // utf-16 surrogate half
    if (valid) {
      out.append(str, pos, len);
      pos += len;
    } else {
      // escape the lead byte only and resync: continuation bytes left behind are
      // themselves invalid and get escaped one by one on the following iterations
      out += fmt::format("\\x{:02x}", lead);
      pos++;
    }
  }
  return out;
}

// inverse of escapeNonUtf8(): recover the original bytes
inline std::string unescapeNonUtf8(std::string_view str) {
  if (!str.starts_with(kNonUtf8Prefix)) return std::string(str);
  str.remove_prefix(kNonUtf8Prefix.size());

  auto hexDigit = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };

  std::string out;
  out.reserve(str.size());
  size_t pos = 0;
  while (pos < str.size()) {
    if (str[pos] == '\\' && pos + 1 < str.size()) {
      if (str[pos + 1] == '\\') {
        out += '\\';
        pos += 2;
        continue;
      }
      if (str[pos + 1] == 'x' && pos + 3 < str.size()) {
        int hi = hexDigit(str[pos + 2]), lo = hexDigit(str[pos + 3]);
        if (hi >= 0 && lo >= 0) {
          out += char(hi * 16 + lo);
          pos += 4;
          continue;
        }
      }
    }
    out += str[pos++];
  }
  return out;
}

}  // namespace hf3fs::analytics
