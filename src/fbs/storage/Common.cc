#include "fbs/storage/Common.h"

#include <cctype>
#include <fmt/format.h>
#include <folly/String.h>
#include <folly/base64.h>

#include "common/utils/Result.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "scn/tuple_return/tuple_return.h"

namespace hf3fs::storage {

ChunkId::ChunkId(uint64_t high, uint64_t low) {
  data_.resize(sizeof(high) + sizeof(low));
  if constexpr (std::endian::native == std::endian::little) {
    high = __builtin_bswap64(high);
    low = __builtin_bswap64(low);
  }
  *(reinterpret_cast<uint64_t *>(&data_[0])) = high;
  *(reinterpret_cast<uint64_t *>(&data_[sizeof(high)])) = low;
}

ChunkId::ChunkId(const ChunkId &baseChunkId, uint64_t chunkIndex)
    : data_(baseChunkId.data_) {
  if (data_.size() < sizeof(uint64_t)) {
    data_.insert(data_.begin(), sizeof(uint64_t) - data_.size(), 0);
    return;
  }

  auto lowPtr = reinterpret_cast<uint64_t *>(&data_[data_.size() - sizeof(uint64_t)]);

  if constexpr (std::endian::native == std::endian::little) {
    *lowPtr = __builtin_bswap64(__builtin_bswap64(*lowPtr) + chunkIndex);
  } else {
    *lowPtr = *lowPtr + chunkIndex;
  }
}

ChunkId ChunkId::incrementedAsBigEndian() const {
  auto data = data_;
  for (auto it = data.rbegin(); it != data.rend(); ++it) {
    if (++*it != 0) {
      break;
    }
  }
  return ChunkId{std::move(data)};
}

ChunkId ChunkId::rangeEndForCurrentChunk() const {
  std::string data;
  data.reserve(data_.size() + 1);
  data.append(data_);
  data.push_back(0);
  return ChunkId{std::move(data)};
}

void ChunkId::describeTo(std::string &out) const {
  static constexpr char kHexDigits[] = "0123456789ABCDEF";
  const auto size = data_.size();
  if (size == 0) return;
  const auto begin = out.size();
  // appended chars are pre-filled with the '-' separators; hex pairs skip over them
  out.resize(begin + 2 * size + (size - 1) / 4, '-');
  char *o = out.data() + begin;
  for (size_t i = 0; i < size; ++i) {
    if (i && i % 4 == 0) ++o;
    const auto byte = uint8_t(data_[i]);
    *o++ = kHexDigits[byte >> 4];
    *o++ = kHexDigits[byte & 0xF];
  }
}

std::string ChunkId::describe() const {
  std::string ret;
  describeTo(ret);
  return ret;
}

std::string_view blobChunkTypeName(uint8_t prefix) {
  return prefix <= static_cast<uint8_t>(ChunkIdPrefix::EC) ? chunkIdPrefixName(prefix) : std::string_view{};
}

std::string ChunkId::describeVerbose() const {
  auto ret = describe();
  if (data_.empty()) return ret;

  auto prefix = static_cast<uint8_t>(data_[0]);

  // Range boundary: single prefix byte used by blobIdRange()/kvBlobIdRange() etc.
  if (data_.size() == 1) {
    if (auto typeName = chunkIdPrefixName(prefix); !typeName.empty()) {
      fmt::format_to(std::back_inserter(ret), " [{} prefix]", typeName);
    }
    return ret;
  }

  // Blob/File chunks: one of the blob layout prefixes (Data..EC), exactly 16 bytes.
  // Layout: [ChunkType:1][reserved:1][inodeId:8][layoutVer:2][chunkIdx:4]
  if (prefix <= static_cast<uint8_t>(ChunkIdPrefix::EC) && data_.size() == 16) {
    auto typeName = blobChunkTypeName(prefix);
    uint64_t inodeId = 0;
    for (int i = 2; i < 10; ++i) inodeId = (inodeId << 8) | uint8_t(data_[i]);
    uint16_t ver = (uint16_t(uint8_t(data_[10])) << 8) | uint8_t(data_[11]);
    uint32_t chunk = 0;
    for (int i = 12; i < 16; ++i) chunk = (chunk << 8) | uint8_t(data_[i]);
    if (ver == 0) {
      fmt::format_to(std::back_inserter(ret), " [{} inode={:#x} chunk={}]", typeName, inodeId, chunk);
    } else {
      fmt::format_to(std::back_inserter(ret), " [{} inode={:#x} ver={} chunk={}]", typeName, inodeId, ver, chunk);
    }
  }
  // KvCache chunks: prefix 0x10~0x13.
  // Layout: [KvChunkType:1][physicalKey = table + ':' + logicalKey]
  else if (prefix >= static_cast<uint8_t>(ChunkIdPrefix::KvData) &&
           prefix <= static_cast<uint8_t>(ChunkIdPrefix::KvEC) && data_.size() > 1) {
    auto typeName = chunkIdPrefixName(prefix);
    std::string_view physicalKey(data_.data() + 1, data_.size() - 1);
    auto colonPos = physicalKey.find(':');
    // Display a key string: printable ASCII as-is, otherwise b[hex] (same as kvcache displayKey).
    // Uses b[...] (brackets) because " and ' are stripped by ArgsParser's shell-style tokenizer.
    auto kvDisplayKey = [](std::string_view s) -> std::string {
      for (unsigned char c : s) {
        if (c < 0x20 || c > 0x7e) {
          return fmt::format("b[{}]", folly::hexlify(s));
        }
      }
      return std::string(s);
    };
    if (colonPos != std::string_view::npos) {
      auto table = physicalKey.substr(0, colonPos);
      auto logicalKey = physicalKey.substr(colonPos + 1);
      return fmt::format("[{} table={} key={}]", typeName, table, kvDisplayKey(logicalKey));
    } else {
      // No table prefix — print whole physicalKey as key.
      return fmt::format("[{} key={}]", typeName, kvDisplayKey(physicalKey));
    }
  }

  return ret;
}

Result<ChunkId> ChunkId::fromString(std::string_view str) {
  if (str.empty()) {
    return ChunkId{};
  }
  ChunkId out;
  std::optional<uint8_t> half;
  for (auto ch : str) {
    uint8_t value = 0;
    if ('0' <= ch && ch <= '9') {
      value = ch - '0';
    } else if ('A' <= ch && ch <= 'F') {
      value = ch - 'A' + 10;
    } else if ('a' <= ch && ch <= 'f') {
      value = ch - 'a' + 10;
    } else if (ch == '-') {
      continue;
    } else {
      return makeError(StatusCode::kInvalidFormat, fmt::format("invalid chunk id: {}", str));
    }
    if (half) {
      out.data_.push_back(*half * 16u + value);
      half = std::nullopt;
    } else {
      half = value;
    }
  }
  return out;
}

namespace {

// Parse a decimal or 0x-hex integer from a string_view.
std::optional<uint64_t> parseSemanticNumber(std::string_view s) {
  if (s.empty()) return std::nullopt;
  uint64_t val = 0;
  if (s.size() >= 2 && (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))) {
    for (size_t i = 2; i < s.size(); ++i) {
      char c = s[i];
      val <<= 4;
      if (c >= '0' && c <= '9')
        val |= (c - '0');
      else if (c >= 'a' && c <= 'f')
        val |= (c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        val |= (c - 'A' + 10);
      else
        return std::nullopt;
    }
  } else {
    for (char c : s) {
      if (c < '0' || c > '9') return std::nullopt;
      val = val * 10 + (c - '0');
    }
  }
  return val;
}

// Parse a string value, supporting b[hex] encoding for non-printable bytes
// (same convention as kvcache::displayKey/parseDisplayKey). Also accepts b'hex'
// and b"hex" for backward compatibility.
std::optional<std::string> parseSemanticString(std::string_view s) {
  auto tryUnhex = [](std::string_view hex) -> std::optional<std::string> {
    if (hex.size() % 2 != 0) return std::nullopt;
    std::string out;
    for (size_t i = 0; i < hex.size(); i += 2) {
      auto nibble = [](char c) -> std::optional<uint8_t> {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return std::nullopt;
      };
      auto hi = nibble(hex[i]);
      auto lo = nibble(hex[i + 1]);
      if (!hi || !lo) return std::nullopt;
      out.push_back(static_cast<char>((*hi << 4) | *lo));
    }
    return out;
  };

  if (s.size() >= 4 && s.starts_with("b[") && s.ends_with("]")) {
    return tryUnhex(s.substr(2, s.size() - 3));
  }
  if (s.size() >= 4 && s.starts_with("b'") && s.ends_with("'")) {
    return tryUnhex(s.substr(2, s.size() - 3));
  }
  if (s.size() >= 4 && s.starts_with("b\"") && s.ends_with("\"")) {
    return tryUnhex(s.substr(2, s.size() - 3));
  }
  return std::string(s);
}

// Map a type name to its prefix byte via the central registry, restricted to the
// namespaces whose layout the semantic parser can construct: blob/file (0x00~0x03)
// and KvCache (0x10~0x13). Other registered prefixes have their own id layouts
// that this parser does not understand, so their names are rejected here.
std::optional<uint8_t> typeNameToPrefix(std::string_view name) {
  auto prefix = chunkIdPrefixFromName(name);
  if (!prefix) return std::nullopt;
  if (*prefix <= static_cast<uint8_t>(ChunkIdPrefix::EC) || (*prefix >= static_cast<uint8_t>(ChunkIdPrefix::KvData) &&
                                                             *prefix <= static_cast<uint8_t>(ChunkIdPrefix::KvEC))) {
    return prefix;
  }
  return std::nullopt;
}

bool isKvTypeName(std::string_view name) { return name.starts_with("Kv:"); }

Result<ChunkId> fromSemanticString(std::string_view str) {
  // Trim.
  while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) str.remove_prefix(1);
  while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) str.remove_suffix(1);
  if (str.empty()) return makeError(StatusCode::kInvalidFormat, "empty semantic chunk id");

  // Tokenize by whitespace.
  std::vector<std::string_view> tokens;
  {
    size_t pos = 0;
    while (pos < str.size()) {
      while (pos < str.size() && std::isspace(static_cast<unsigned char>(str[pos]))) ++pos;
      if (pos >= str.size()) break;
      size_t start = pos;
      while (pos < str.size() && !std::isspace(static_cast<unsigned char>(str[pos]))) ++pos;
      tokens.push_back(str.substr(start, pos - start));
    }
  }
  if (tokens.empty()) return makeError(StatusCode::kInvalidFormat, "empty semantic chunk id");

  // Determine if the first token is a type name.
  size_t kvStart = 0;
  std::string_view typeName = "Data";  // default
  if (typeNameToPrefix(tokens[0])) {
    typeName = tokens[0];
    kvStart = 1;
  }

  // Parse key=value pairs.
  std::optional<uint64_t> inode;
  std::optional<uint32_t> ver;
  std::optional<uint64_t> chunk;
  std::optional<std::string> table;
  std::optional<std::string> key;

  for (size_t i = kvStart; i < tokens.size(); ++i) {
    auto eqPos = tokens[i].find('=');
    if (eqPos == std::string_view::npos) {
      return makeError(StatusCode::kInvalidFormat, fmt::format("expected key=value, got '{}'", tokens[i]));
    }
    auto k = tokens[i].substr(0, eqPos);
    auto v = tokens[i].substr(eqPos + 1);

    if (k == "inode") {
      auto num = parseSemanticNumber(v);
      if (!num) return makeError(StatusCode::kInvalidFormat, fmt::format("invalid inode: {}", v));
      inode = *num;
    } else if (k == "ver") {
      auto num = parseSemanticNumber(v);
      if (!num) return makeError(StatusCode::kInvalidFormat, fmt::format("invalid ver: {}", v));
      ver = static_cast<uint32_t>(*num);
    } else if (k == "chunk") {
      auto num = parseSemanticNumber(v);
      if (!num) return makeError(StatusCode::kInvalidFormat, fmt::format("invalid chunk: {}", v));
      chunk = *num;
    } else if (k == "table") {
      auto s = parseSemanticString(v);
      if (!s) return makeError(StatusCode::kInvalidFormat, fmt::format("invalid table: {}", v));
      table = std::move(*s);
    } else if (k == "key") {
      auto s = parseSemanticString(v);
      if (!s) return makeError(StatusCode::kInvalidFormat, fmt::format("invalid key: {}", v));
      key = std::move(*s);
    } else {
      return makeError(StatusCode::kInvalidFormat, fmt::format("unknown field: {}", k));
    }
  }

  if (isKvTypeName(typeName)) {
    // KV chunk: [prefix][physicalKey] where physicalKey = table:key or just key.
    auto prefix = typeNameToPrefix(typeName);
    if (!table && !key)
      return makeError(StatusCode::kInvalidFormat, "KV chunk requires 'key=' (and optionally 'table=')");
    std::string physicalKey;
    if (table) physicalKey += *table;
    if (table && key) physicalKey += ':';
    if (key) physicalKey += *key;
    std::string data;
    data.push_back(static_cast<char>(*prefix));
    data += physicalKey;
    return ChunkId{std::move(data)};
  }

  // Blob/file chunk: [prefix][reserved=0][inode BE8][ver BE2][chunk BE4]  (16 bytes).
  if (!inode) return makeError(StatusCode::kInvalidFormat, "blob chunk requires 'inode='");
  auto prefix = typeNameToPrefix(typeName);
  uint64_t inodeVal = *inode;
  uint16_t verVal = ver.value_or(0);
  uint64_t chunkVal = chunk.value_or(0);

  // We can use meta::ChunkId to handle the big-endian encoding, then fix up byte 0.
  meta::ChunkId metaChunk(meta::InodeId(inodeVal), meta::LayoutVersion(verVal), static_cast<uint32_t>(chunkVal));
  std::string data = metaChunk.pack();
  data[0] = static_cast<char>(*prefix);
  return ChunkId{std::move(data)};
}

}  // namespace

Result<ChunkId> ChunkId::fromVerboseString(std::string_view str) {
  // Trim whitespace.
  while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) str.remove_prefix(1);
  while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) str.remove_suffix(1);
  if (str.empty()) return ChunkId{};

  // Strip ChunkId(...) wrapper if present (copy-paste from describeVerbose output).
  if (str.starts_with("ChunkId(") && str.ends_with(")")) {
    str = str.substr(8, str.size() - 9);
  }

  // Extract semantic part in brackets [...] if present (describeVerbose output).
  // Skip when '=' appears before the bracket — then the bracket belongs to a bare
  // semantic value like key=b[hex], handled below.
  auto bracketPos = str.find('[');
  if (bracketPos != std::string_view::npos && str.substr(0, bracketPos).find('=') == std::string_view::npos) {
    auto closePos = str.rfind(']');
    if (closePos != std::string_view::npos && closePos > bracketPos) {
      auto semantic = str.substr(bracketPos + 1, closePos - bracketPos - 1);
      auto result = fromSemanticString(semantic);
      if (result) return result;
    }
    // Semantic parsing failed (e.g. a "[BlobKv:Meta prefix]" annotation whose layout
    // this parser doesn't understand). Parse only the hex prefix before the bracket,
    // so describeVerbose() output such as "20 [BlobKv:Meta prefix]" round-trips back
    // to the single 0x20 byte.
    str = str.substr(0, bracketPos);
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) str.remove_suffix(1);
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) str.remove_prefix(1);
  }

  // Bare semantic string without brackets, e.g. "Data inode=0x346 chunk=11".
  if (str.find('=') != std::string_view::npos) {
    return fromSemanticString(str);
  }

  // No semantic part (or semantic parsing failed) — parse as raw hex.
  return fromString(str);
}

GlobalKey GlobalKey::fromFileOffset(const std::vector<VersionedChainId> &chainIds,
                                    const ChunkId &baseChunkId,
                                    const size_t chunkSize,
                                    const size_t fileOffset) {
  size_t chunkIndex = fileOffset / chunkSize;
  if (chunkIndex > UINT32_MAX) return {};

  ChunkId chunkId(baseChunkId, chunkIndex);
  return {chainIds[chunkIndex], chunkId};
}

}  // namespace hf3fs::storage

namespace hf3fs::serde {
namespace {

template <typename Buffer>
Result<Void> decodeBase64(Buffer &bytes, In<JsonObject> &in) {
  auto encoded = in.parseString();
  RETURN_ON_ERROR(encoded);
  Buffer decoded(folly::base64DecodedSize(*encoded), 0);
  if (!folly::base64DecodeRuntime(*encoded, reinterpret_cast<char *>(decoded.data())).is_success) {
    return makeError(StatusCode::kSerdeInvalidJson, "invalid base64 data");
  }
  bytes = std::move(decoded);
  return Void{};
}

}  // namespace

void SerdeMethod<storage::UInt8Vector>::serializeRpcJson(const storage::UInt8Vector &o, Out<JsonObject> &out) {
  out.value(folly::base64Encode(o));
}

Result<Void> SerdeMethod<storage::UInt8Vector>::deserializeRpcJson(storage::UInt8Vector &o, In<JsonObject> &in) {
  return decodeBase64(o.data, in);
}

void SerdeMethod<storage::InlineData>::serializeRpcJson(const storage::InlineData &o, Out<JsonObject> &out) {
  out.value(folly::base64Encode(o));
}

Result<Void> SerdeMethod<storage::InlineData>::deserializeRpcJson(storage::InlineData &o, In<JsonObject> &in) {
  return decodeBase64(o, in);
}

}  // namespace hf3fs::serde
