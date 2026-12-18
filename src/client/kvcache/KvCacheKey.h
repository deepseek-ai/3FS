#pragma once

#include <cstdint>
#include <folly/String.h>
#include <optional>
#include <string>
#include <string_view>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::kvcache {

using hf3fs::storage::ChunkId;

// ============================================================================
// BinaryKey — string wrapper that prints as hex when containing non-printable bytes
// ============================================================================

/// Thin wrapper around std::string for keys that may contain binary data.
/// fmt prints printable ASCII as-is, otherwise as b'hex'.
struct BinaryKey {
  std::string str;

  BinaryKey() = default;
  BinaryKey(std::string s)
      : str(std::move(s)) {}
  BinaryKey(std::string_view s)
      : str(s) {}
  BinaryKey(const char *s)
      : str(s) {}

  operator const std::string &() const { return str; }

  bool empty() const { return str.empty(); }
  size_t size() const { return str.size(); }
  const char *data() const { return str.data(); }
  const char *c_str() const { return str.c_str(); }
  auto begin() const { return str.begin(); }
  auto end() const { return str.end(); }
};

// ============================================================================
// KvBlobKey — unique key identifying a blob in the KvCache tree
// ============================================================================

/// Unique key identifying a blob in the KvCache tree.
struct KvBlobKey {
  std::string key;                  // Blob unique identifier
  std::string root;                 // Root key of the tree
  uint32_t depth = 0;               // Depth in the tree (root node depth=0)
  std::optional<std::string> etag;  // Optional ETag for conditional read/write. Must be globally unique (UUID).

  KvBlobKey() = default;
  KvBlobKey(std::string key, std::string root, uint32_t depth, std::optional<std::string> etag = std::nullopt)
      : key(std::move(key)),
        root(std::move(root)),
        depth(depth),
        etag(std::move(etag)) {}

  /// Validate key consistency.
  Result<Void> validate() const {
    if (key.empty()) {
      return makeError(StorageClientCode::kInvalidArg, "blob key is empty");
    }
    if (root.empty()) {
      return makeError(StorageClientCode::kInvalidArg, "blob root key is empty");
    }
    if (depth == 0 && key != root) {
      return makeError(StorageClientCode::kInvalidArg, "depth=0 but key != root");
    }
    if (etag.has_value() && etag->empty()) {
      return makeError(StorageClientCode::kInvalidArg, "etag must not be empty when provided");
    }
    return Void{};
  }

  /// Parse "key@root:depth" (or simplified "key") back into a KvBlobKey.
  /// Key components in b'hex' format are automatically decoded.
  static Result<KvBlobKey> fromString(const std::string &s);
};

// ============================================================================
// Table name validation and physical key encoding/decoding
// ============================================================================

/// Validate table name: 1-16 bytes, no ':'.
inline Result<Void> validateTableName(const std::string &table) {
  if (table.empty() || table.size() > 16) {
    return makeError(StorageClientCode::kInvalidArg, "table name must be 1-16 bytes");
  }
  if (table.find(':') != std::string::npos) {
    return makeError(StorageClientCode::kInvalidArg, "table name must not contain ':'");
  }
  return Void{};
}

/// Construct physical key = table + ':' + logicalKey.
inline BinaryKey makePhysicalKey(const std::string &table, const std::string &logicalKey) {
  std::string result;
  result.reserve(table.size() + 1 + logicalKey.size());
  result.append(table);
  result.push_back(':');
  result.append(logicalKey);
  return BinaryKey(std::move(result));
}

/// Strip known table prefix from physical key, returns logical key.
inline BinaryKey parsePhysicalKey(const std::string &physicalKey, const std::string &table) {
  auto prefixLen = table.size() + 1;  // table + ':'
  return BinaryKey(physicalKey.substr(prefixLen));
}

/// Convert a KvBlobKey (key string) to a ChunkId with KvDataChunk (0x10) prefix.
///
/// The ChunkId is formed by prepending the KvDataChunk prefix byte to the key bytes.
///
/// @param key  The blob key string.
/// @return ChunkId with 0x10 prefix.
inline ChunkId blobKeyToChunkId(const std::string &key) {
  std::string id;
  id.reserve(1 + key.size());
  id.push_back(static_cast<char>(KvChunkType::KvDataChunk));
  id.append(key);
  return ChunkId(std::move(id));
}

// ============================================================================
// Key display and parsing — binary-safe printing and round-trip serialization
// ============================================================================

/// Display a binary string: printable ASCII as-is, otherwise b[hex].
/// Uses b[...] (brackets) because " and ' are stripped by ArgsParser's shell-style tokenizer.
inline std::string displayKey(std::string_view s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c > 0x7e) {
      return fmt::format("b[{}]", folly::hexlify(s));
    }
  }
  return std::string(s);
}

/// Parse a display-formatted key: b[hex], b"hex", or b'hex' → unhexlify, otherwise as-is.
/// Inverse of displayKey(). Accepts b"..." and b'...' for backward compatibility.
inline Result<std::string> parseDisplayKey(const std::string &s) {
  auto tryUnhex = [](const std::string &hex) -> std::optional<std::string> {
    std::string out;
    if (!folly::unhexlify(hex, out)) return std::nullopt;
    return out;
  };
  if (s.size() >= 3 && s.starts_with("b[") && s.ends_with("]")) {
    if (auto r = tryUnhex(s.substr(2, s.size() - 3))) return *r;
    return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "invalid hex in b[...]: '{}'", s);
  }
  if (s.size() >= 3 && s.starts_with("b\"") && s.ends_with("\"")) {
    if (auto r = tryUnhex(s.substr(2, s.size() - 3))) return *r;
    return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "invalid hex in b\"...\": '{}'", s);
  }
  if (s.size() >= 3 && s.starts_with("b'") && s.ends_with("'")) {
    if (auto r = tryUnhex(s.substr(2, s.size() - 3))) return *r;
    return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "invalid hex in b'...': '{}'", s);
  }
  return s;
}

/// Parse "key@root:depth" (or simplified "key") back into a KvBlobKey.
inline Result<KvBlobKey> KvBlobKey::fromString(const std::string &s) {
  // Find '@' separator (not inside b[...], b"...", or b'...')
  std::string::size_type atPos = std::string::npos;
  char bQuoteChar = 0;
  bool inBracket = false;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '[' && i > 0 && s[i - 1] == 'b') {
      inBracket = true;  // enter b[...]
    } else if (s[i] == ']' && inBracket) {
      inBracket = false;  // exit b[...]
    } else if ((s[i] == '\'' || s[i] == '"') && i > 0 && s[i - 1] == 'b') {
      bQuoteChar = s[i];  // enter b'...' or b"..."
    } else if (s[i] == bQuoteChar) {
      bQuoteChar = 0;  // exit
    }
    if (!inBracket && !bQuoteChar && s[i] == '@') {
      atPos = i;
    }
  }

  if (atPos == std::string::npos) {
    // Simplified form: just key, depth=0, root=key
    auto keyResult = parseDisplayKey(s);
    RETURN_ON_ERROR(keyResult);
    return KvBlobKey(*keyResult, *keyResult, 0);
  }

  auto keyPart = s.substr(0, atPos);
  auto rest = s.substr(atPos + 1);  // root:depth

  // Find last ':' in rest for depth
  auto colonPos = rest.rfind(':');
  if (colonPos == std::string::npos) {
    return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "missing ':depth' in blob key: '{}'", s);
  }

  auto rootPart = rest.substr(0, colonPos);
  auto depthStr = rest.substr(colonPos + 1);

  auto keyResult = parseDisplayKey(keyPart);
  RETURN_ON_ERROR(keyResult);
  auto rootResult = parseDisplayKey(rootPart);
  RETURN_ON_ERROR(rootResult);

  uint32_t depth = 0;
  try {
    depth = std::stoul(depthStr);
  } catch (...) {
    return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "invalid depth '{}' in blob key: '{}'", depthStr, s);
  }

  return KvBlobKey(*keyResult, *rootResult, depth);
}

}  // namespace hf3fs::kvcache

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::kvcache::BinaryKey> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::kvcache::BinaryKey &k, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(), "{}", hf3fs::kvcache::displayKey(k.str));
  }
};

template <>
struct formatter<hf3fs::kvcache::KvBlobKey> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::kvcache::KvBlobKey &bk, FormatContext &ctx) const {
    auto keyStr = hf3fs::kvcache::displayKey(bk.key);
    if (bk.depth == 0 && bk.key == bk.root) {
      return fmt::format_to(ctx.out(), "{}", keyStr);
    }
    return fmt::format_to(ctx.out(), "{}@{}:{}", keyStr, hf3fs::kvcache::displayKey(bk.root), bk.depth);
  }
};

FMT_END_NAMESPACE
