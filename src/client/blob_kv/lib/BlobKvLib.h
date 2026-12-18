#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "BlobKvLibTypes.h"

namespace hf3fs::blob_kv::internal {
struct TableAccess;
}  // namespace hf3fs::blob_kv::internal

namespace hf3fs::blob_kv::lib {

class Table;
struct TableResult;
class PreparedBatchGet;
class BlobReader;
struct OpenBlobResult;
struct BlobReadResult;
class BlobWriter;
struct OpenWriteResult;

/// Synchronous C++ facade and owner for the BlobKV client runtime.
///
/// Owns process-facing client resources (net, mgmtd sessions, executor binding)
/// and the async blob_kv::Client. Frontends only translate their request types
/// and call these blocking methods.
class HF3FS_BLOB_KV_API BlobKvLibClient {
 public:
  explicit BlobKvLibClient(const std::string &configPath);
  ~BlobKvLibClient();

  BlobKvLibClient(const BlobKvLibClient &) = delete;
  BlobKvLibClient &operator=(const BlobKvLibClient &) = delete;

  /// Create in the configured placement. Existing names are rejected.
  /// A failed create may have committed; callers can explicitly open the name.
  TableResult createTable(std::string_view name, std::optional<uint64_t> timeoutUs);
  /// [Experimental] Overload accepting `CreateTableOptions` (subject to incompatible changes).
  TableResult createTable(std::string_view name, const CreateTableOptions &options, std::optional<uint64_t> timeoutUs);
  /// A missing or deleted table fails with kChunkNotFound. An archived table opens read-only: its puts and deletes fail
  /// with kReadOnlyMode. Operators archive and delete tables; an open Table keeps the state it was opened with.
  TableResult openTable(std::string_view name, std::optional<uint64_t> timeoutUs);

  /// Stop this client's resources. The last SDK client also stops IB if the SDK
  /// started it; a host-provided IB runtime remains the host's responsibility.
  /// Invalidates all Table handles. Call before process exit, with no requests
  /// in flight through either Client or Table. Idempotent.
  void close();

 private:
  friend class Table;
  friend class BlobReader;
  friend class BlobWriter;
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

/// Fixed table identity sharing the client's runtime. Releasing a handle never
/// deletes the table; the last owner releases the runtime unless explicitly closed.
class HF3FS_BLOB_KV_API Table {
 public:
  const TableInfo &info() const;
  // Export raw (pointer, count) methods across the .so boundary rather than std::span by value
  // because GCC 10 (Ubuntu 20.04) and GCC 11+ (Ubuntu 22.04/24.04) use reversed std::span layouts.
  /// overwrite=false rejects live values but may replace older tombstones.
  /// overwrite=true uses timestamp LWW; losing to a live value succeeds without writing.
  std::vector<PutResult> batchPut(const PutRequest *reqs,
                                  size_t count,
                                  bool overwrite,
                                  std::optional<uint64_t> timeoutUs);
  std::vector<GetResult> batchGet(const GetRequest *reqs,
                                  size_t count,
                                  bool metaOnly,
                                  std::optional<uint64_t> timeoutUs);
  /// Two-phase `batchGet` for reading full values directly into caller-allocated output buffers.
  /// Phase 1 looks up key metadata on SSD and plans value sizes; attach destination buffers via
  /// `PreparedBatchGet::setOutputBuffer`, then pass the object to `finishBatchGet` on the same `Table`.
  PreparedBatchGet prepareBatchGet(const GetRequest *reqs, size_t count, std::optional<uint64_t> timeoutUs);
  /// Phase 2 of two-phase `batchGet`: reads values into attached buffers (or `GetResult::data` for
  /// unattached slots and missing-Blob re-read replacements).
  /// For each item with `res.status.ok() && res.found`:
  /// - `res.size == 0`: empty value.
  /// - `res.size > 0 && res.data.empty()`: `res.size` bytes were written directly into the attached buffer.
  /// - `res.size > 0 && !res.data.empty()`: payload (`res.data.size() == res.size`) is returned in `res.data`
  ///   (either no buffer was attached, or a missing-Blob re-read replaced the value; a re-read `res.size` may
  ///   differ from Phase-1 `valueSize(index)`, or yield `!res.found` if the key was deleted).
  std::vector<GetResult> finishBatchGet(PreparedBatchGet prepared);
  std::vector<DeleteResult> batchDelete(const DeleteRequest *reqs, size_t count, std::optional<uint64_t> timeoutUs);

  /// [Experimental] Open a key for sequential or positional range reading (subject to incompatible changes).
  OpenBlobResult openBlob(std::string_view key, std::optional<uint64_t> timeoutUs);

  /// [Experimental] Open a key of known `totalSize` for sequential chunked writing (subject to incompatible changes).
  OpenWriteResult openWrite(std::string_view key,
                            uint64_t totalSize,
                            const BlobWriteOptions &options,
                            std::optional<uint64_t> timeoutUs);

 private:
  friend class BlobKvLibClient;
  friend class PreparedBatchGet;
  friend struct internal::TableAccess;  // In-tree entry points that are not part of the SDK.
  struct Impl;
  HF3FS_BLOB_KV_NO_EXPORT explicit Table(std::shared_ptr<Impl> impl);
  std::shared_ptr<Impl> impl_;
};

struct TableResult {
  Status status;
  std::optional<Table> table;  // Present on success.
};

/// Non-thread-safe, move-only state between `Table::prepareBatchGet` and `Table::finishBatchGet`.
/// Retains the table handle's immutable config until `finishBatchGet` completes; invalidated by
/// `BlobKvLibClient::close()`. Moved-from instances are empty (`size() == 0`, `valueSize(...) == 0`).
class HF3FS_BLOB_KV_API PreparedBatchGet {
 public:
  ~PreparedBatchGet();
  PreparedBatchGet(const PreparedBatchGet &) = delete;
  PreparedBatchGet &operator=(const PreparedBatchGet &) = delete;
  PreparedBatchGet(PreparedBatchGet &&) noexcept;
  PreparedBatchGet &operator=(PreparedBatchGet &&) noexcept;

  /// Number of requests in the prepared batch (matches `count` passed to `prepareBatchGet`).
  [[nodiscard]] size_t size() const noexcept;
  /// Logical size of the value `finishBatchGet` plans to read for `index`; 0 when nothing will be read
  /// (missing key, empty value, per-item/batch error, or out-of-range `index`).
  [[nodiscard]] uint64_t valueSize(size_t index) const noexcept;
  /// Attach a caller-owned destination buffer for `index`. `dst` must hold `size == valueSize(index)` bytes
  /// and remain valid until `Table::finishBatchGet` returns; a size mismatch fails the item with `kInvalidArg`.
  /// No-op when `valueSize(index) == 0`. Both HDD and SSD-inline values write directly into `dst`; a rare
  /// missing-Blob re-read falls back to returning the replacement payload in `GetResult::data`.
  void setOutputBuffer(size_t index, uint8_t *dst, size_t size);

 private:
  friend class Table;
  struct Impl;
  HF3FS_BLOB_KV_NO_EXPORT explicit PreparedBatchGet(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

/// [Experimental] Result of `BlobReader::readNext` (subject to incompatible changes).
struct BlobReadResult {
  Status status;
  uint64_t bytesRead = 0;  // 0 with status.ok() indicates EOF (when dst is non-empty).
};

/// [Experimental] Non-thread-safe, move-only sequential and stateless positional multi-range reader for one BlobKV key
/// (subject to incompatible changes). At most one read (`readNext` or `readRanges`) may be in flight at a time.
/// Invalidated by `BlobKvLibClient::close()`; moved-from instances are unusable.
class HF3FS_BLOB_KV_API BlobReader {
 public:
  ~BlobReader();
  BlobReader(const BlobReader &) = delete;
  BlobReader &operator=(const BlobReader &) = delete;
  BlobReader(BlobReader &&) noexcept;
  BlobReader &operator=(BlobReader &&) noexcept;

  /// Logical value size in bytes.
  [[nodiscard]] uint64_t size() const noexcept;
  /// Unread bytes remaining for sequential `readNext` until EOF (unaffected by `readRanges`).
  [[nodiscard]] uint64_t remaining() const noexcept;
  /// Expected whole-value CRC32C from key metadata.
  [[nodiscard]] uint32_t crc32c() const noexcept;
  /// User tags attached to the key.
  [[nodiscard]] const std::map<std::string, std::string> &tags() const noexcept;
  /// Read up to `size` bytes sequentially into `dst`; verifies `crc32c()` at EOF when enabled.
  /// Prefer large reads (e.g., 64 MiB) to amortize HDD RPC overhead.
  BlobReadResult readNext(uint8_t *dst, size_t size, std::optional<uint64_t> timeoutUs);
  /// Read each `(offset, dst, size)` range (`pread`-style) into its caller buffer without mutating sequential cursor or
  /// CRC state. Non-empty source `[offset, offset + size)` ranges may appear in any order and may touch end-to-end, but
  /// must not overlap (`size == 0` ranges are ignored for overlap checks). Fails upfront with `kInvalidArg` (0 RPCs) if
  /// `count != 0 && ranges == nullptr`, if any `dst == nullptr && size != 0`, if any range exceeds `BlobReader::size()`
  /// (`offset > BlobReader::size() || size > BlobReader::size() - offset`), or if non-empty source ranges or output
  /// buffers overlap. On `OK`, every buffer is completely filled; on error, contents are unspecified. HDD reads verify
  /// per-ReadIO physical CRC32C; whole-value `crc32c()` is checked only by sequential `readNext` at EOF.
  Status readRanges(const BlobReadRange *ranges, size_t count, std::optional<uint64_t> timeoutUs);

 private:
  friend class Table;
  struct Impl;
  HF3FS_BLOB_KV_NO_EXPORT explicit BlobReader(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

/// [Experimental] Result of `Table::openBlob` (subject to incompatible changes).
struct OpenBlobResult {
  Status status;
  std::optional<BlobReader> reader;  // Present when status.ok() and the key exists.
};

/// [Experimental] Non-thread-safe, move-only sequential writer for one BlobKV key (subject to incompatible changes).
/// Streams data to HDD chunks on `write()` and publishes SSD metadata atomically on `commit()`.
/// Invalidated by `BlobKvLibClient::close()`; moved-from instances are unusable.
class HF3FS_BLOB_KV_API BlobWriter {
 public:
  ~BlobWriter();
  BlobWriter(const BlobWriter &) = delete;
  BlobWriter &operator=(const BlobWriter &) = delete;
  BlobWriter(BlobWriter &&) noexcept;
  BlobWriter &operator=(BlobWriter &&) noexcept;

  /// Expected total logical size declared at `openWrite()`.
  [[nodiscard]] uint64_t size() const noexcept;
  /// Total logical bytes accepted by `write()` so far.
  [[nodiscard]] uint64_t writtenBytes() const noexcept;
  /// Whether `commit()` succeeded or `abort()` has completed cleanup.
  [[nodiscard]] bool isFinished() const noexcept;

  /// Append bytes sequentially; prefer large writes (e.g., 64 MiB) to amortize HDD RPC overhead.
  /// Any failure other than byte-count overflow leaves the writer unusable (not retryable); call `abort()` to
  /// promptly close any open Allocation.
  Status write(const uint8_t *data, size_t size, std::optional<uint64_t> timeoutUs);
  /// Flush remaining buffered bytes and publish key metadata atomically.
  /// The whole upload must finish within 10 minutes of the first HDD flush; once it elapses, the next flushing
  /// `write()` or `commit()` fails with `kTimeout`.
  /// Any failure other than byte-count mismatch leaves the writer unusable (not retryable); call `abort()` to
  /// promptly close any open Allocation.
  Status commit(std::optional<uint64_t> timeoutUs);
  /// Close any open Allocation as wholly unpublished so maintenance reclaims written HDD chunks after
  /// `pending_timeout_s`; idempotent once cleanup succeeds.
  Status abort(std::optional<uint64_t> timeoutUs);

 private:
  friend class Table;
  struct Impl;
  HF3FS_BLOB_KV_NO_EXPORT explicit BlobWriter(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

/// [Experimental] Result of `Table::openWrite` (subject to incompatible changes).
struct OpenWriteResult {
  Status status;
  std::optional<BlobWriter> writer;  // Present when status.ok().
};

}  // namespace hf3fs::blob_kv::lib
