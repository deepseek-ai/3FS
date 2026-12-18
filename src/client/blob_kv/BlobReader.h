#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/lib/BlobKvLibTypes.h"
#include "common/utils/Coroutine.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::blob_kv {

class Client;

inline constexpr auto kDefaultBlobReaderRefreshInterval = std::chrono::minutes(5);
inline constexpr auto kDefaultBlobReaderReadGrace = std::chrono::minutes(9) + std::chrono::seconds(30);

using lib::BlobReadRange;

/// [Experimental] Non-thread-safe, move-only sequential and stateless positional multi-range reader for one BlobKV key
/// (subject to incompatible changes). At most one read (readNext or readRanges) may be in flight at a time.
/// Must not outlive the `Client` that opened it (or `Client::stop()`); moved-from instances are unusable.
class BlobReader {
 public:
  ~BlobReader();
  BlobReader(const BlobReader &) = delete;
  BlobReader &operator=(const BlobReader &) = delete;
  BlobReader(BlobReader &&) noexcept;
  BlobReader &operator=(BlobReader &&) noexcept;

  [[nodiscard]] uint64_t size() const noexcept;
  [[nodiscard]] uint64_t remaining() const noexcept;
  [[nodiscard]] uint32_t crc32c() const noexcept;
  [[nodiscard]] const std::map<std::string, std::string> &tags() const noexcept;

  /// Read up to `dst.size()` bytes sequentially into `dst`; returns `0` at EOF.
  /// Verifies whole-value CRC32C at EOF when `verify_read_crc` is enabled.
  CoTryTask<uint64_t> readNext(std::span<uint8_t> dst, std::optional<uint64_t> timeoutUs);

  /// Read each `(offset, dst, size)` range (`pread`-style) into its caller buffer without mutating sequential cursor or
  /// CRC state. Non-empty source `[offset, offset + size)` ranges may appear in any order and may touch end-to-end, but
  /// must not overlap (`size == 0` ranges are ignored for overlap checks). Fails upfront with `kInvalidArg` (0 RPCs) if
  /// any `dst == nullptr && size != 0`, if any range exceeds `size()` (`offset > size() || size > size() - offset`), or
  /// if non-empty source ranges or output buffers overlap. On `OK`, every buffer is completely filled; on error,
  /// contents are unspecified. HDD reads verify per-ReadIO physical CRC32C; whole-value `crc32c()` is checked only by
  /// sequential `readNext` at EOF.
  CoTryTask<Void> readRanges(std::span<const BlobReadRange> ranges, std::optional<uint64_t> timeoutUs);

  void TEST_setClock(std::function<SteadyClock::time_point()> clock);

 private:
  friend class Client;
  struct Impl;
  explicit BlobReader(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace hf3fs::blob_kv
