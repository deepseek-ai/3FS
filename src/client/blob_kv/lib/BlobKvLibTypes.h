#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace hf3fs::blob_kv::lib {

// The library is built with hidden visibility, so only HF3FS_BLOB_KV_API declarations are exported. A class nested in
// an exported class inherits its visibility; HF3FS_BLOB_KV_NO_EXPORT keeps such private implementation classes hidden.
#ifndef HF3FS_BLOB_KV_API
#if defined(__GNUC__) || defined(__clang__)
#define HF3FS_BLOB_KV_API __attribute__((visibility("default")))
#else
#define HF3FS_BLOB_KV_API
#endif
#endif

#ifndef HF3FS_BLOB_KV_NO_EXPORT
#if defined(__GNUC__) || defined(__clang__)
#define HF3FS_BLOB_KV_NO_EXPORT __attribute__((visibility("hidden")))
#else
#define HF3FS_BLOB_KV_NO_EXPORT
#endif
#endif

/// Stable, standard-library-only status exposed by the released C++ facade.
/// Internal hf3fs::Status and Result<T> types do not cross the SDK boundary.
struct Status {
  int32_t code = 0;
  std::string message;

  [[nodiscard]] bool ok() const noexcept { return code == 0; }
};

/// Whether a Status code is transient: calling again with a new timeout may succeed. The SDK has
/// already retried such errors within the request deadline; non-retryable errors (invalid
/// arguments, corruption, no space, ChunkAlreadyExists, StaleVersion, a missing table, writes to an archived table, bad
/// configuration and unknown codes) need a fixed request or an operator.
///
/// Retryable does not mean safe to repeat: a timed-out write may already have taken effect, and an
/// overwrite=false retry can then report ChunkAlreadyExists. Retry only the failed items of a batch.
[[nodiscard]] HF3FS_BLOB_KV_API bool isRetryable(int32_t code) noexcept;

struct PutRequest {
  std::string key;
  /// The buffer [data, data + size) must remain valid and unmodified until the
  /// synchronous batchPut call returns. data may be null only when size is 0.
  const uint8_t *data = nullptr;
  uint64_t size = 0;
  std::map<std::string, std::string> tags{};
};

struct PutResult {
  Status status;
};

struct GetRequest {
  std::string key;
};

struct GetResult {
  Status status;
  bool found = false;
  /// Value bytes; empty for empty values, meta-only reads, and values written directly into a
  /// caller-attached `PreparedBatchGet` output buffer.
  std::vector<uint8_t> data;
  uint32_t crc32 = 0;
  std::map<std::string, std::string> tags;
  /// Logical value size in bytes, including meta-only reads; valid when status.ok() && found.
  uint64_t size = 0;
};

struct DeleteRequest {
  std::string key;
};

struct DeleteResult {
  Status status;
  /// True when the LWW delete replaced a live value with a tombstone.
  bool found = false;
};

struct TableInfo {
  std::string id;  // UUID in canonical hexadecimal form.
  std::string name;
  uint64_t createdAtUs = 0;
};

/// [Experimental] Options for `BlobKvLibClient::createTable` (subject to incompatible changes).
struct CreateTableOptions {
  /// Enable SSD inline small values (4 KiB MetaChunk threshold) and set `incompat:inline_values` on the new table.
  bool enableInlineValues = false;
  /// Optional per-table max user key length in bytes (std::nullopt uses default 128; supported range [128, 1024]).
  /// Values > 128 set `incompat:long_keys` on the new table.
  std::optional<uint32_t> maxKeyLen = std::nullopt;
};

/// [Experimental] Options for `Table::openWrite` (subject to incompatible changes).
struct BlobWriteOptions {
  std::map<std::string, std::string> tags{};
  bool overwrite = true;
};

/// [Experimental] Target logical range `[offset, offset + size)` for `BlobReader::readRanges`
/// (subject to incompatible changes). `[dst, dst + size)` must remain valid until `readRanges` completes;
/// `dst` may be null only when `size == 0`.
struct BlobReadRange {
  uint64_t offset = 0;
  uint8_t *dst = nullptr;
  size_t size = 0;
};

}  // namespace hf3fs::blob_kv::lib
