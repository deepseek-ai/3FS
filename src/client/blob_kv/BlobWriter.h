#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::blob_kv {

class Client;

/// Number of full chunks (~64 MiB at 16 MiB chunk_size) buffered before flushing a concurrent HDD batch.
inline constexpr uint32_t kBlobWriterFlushChunks = 4;

/// Maximum elapsed time from the first HDD flush through `commit()` (10 min fits comfortably within
/// maintenance defaults `pending.settle_unclosed_after = 30 min` and `leak_sweep.min_age = 1 day`).
inline constexpr auto kBlobWriterMaxUploadWindow = std::chrono::minutes(10);

/// [Experimental] Options for `Client::openWrite` (subject to incompatible changes).
struct BlobWriteOptions {
  std::map<std::string, std::string> tags;
  bool overwrite = true;
};

/// [Experimental] Non-thread-safe, move-only sequential writer for one BlobKV key of known total size
/// (subject to incompatible changes).
/// Buffers up to `kBlobWriterFlushChunks` chunks (~64 MiB), writes one SSD Allocation before the first HDD flush,
/// streams chunks to HDD within `kBlobWriterMaxUploadWindow` (10 min, shared end-to-end deadline with `commit()`),
/// and publishes the SSD `KeyRecord` on `commit()`.
/// Must not outlive the `Client` that opened it (or `Client::stop()`); moved-from instances are unusable.
class BlobWriter {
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

  /// Append bytes sequentially; buffers up to `kBlobWriterFlushChunks` chunks before flushing to HDD.
  /// Any failure other than byte-count overflow leaves the writer unusable (not retryable); call `abort()` to
  /// promptly close any open Allocation.
  CoTryTask<void> write(std::span<const uint8_t> data, std::optional<uint64_t> timeoutUs);

  /// Flush remaining buffered bytes, publish KeyRecord (LWW), and close the Allocation.
  /// Must be called after writing exactly `size()` bytes and within `kBlobWriterMaxUploadWindow` of the first HDD
  /// flush. Any failure other than byte-count mismatch leaves the writer unusable (not retryable); call `abort()` to
  /// promptly close any open Allocation.
  CoTryTask<void> commit(std::optional<uint64_t> timeoutUs);

  /// Close any open Allocation as wholly unpublished so maintenance reclaims written HDD chunks after
  /// `pending_timeout_s`; idempotent once cleanup succeeds.
  CoTryTask<void> abort(std::optional<uint64_t> timeoutUs);

  void TEST_setClock(std::function<SteadyClock::time_point()> clock);

 private:
  friend class Client;
  struct Impl;
  explicit BlobWriter(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace hf3fs::blob_kv
