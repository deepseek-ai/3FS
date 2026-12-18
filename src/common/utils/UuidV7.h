#pragma once

#include <atomic>
#include <cstdint>

#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"

namespace hf3fs {

// RFC 9562 UUIDv7 helpers operating on plain `hf3fs::Uuid` values so consumers remain unaware of how an ID was minted.
struct UuidV7 {
  UuidV7() = delete;

  // Maximum timestamp representable in RFC 9562 UUIDv7 (48-bit Unix ms + 999 us = 10889-08-02T05:31:50.655999Z).
  static constexpr uint64_t kMaxUnixMs = (uint64_t{1} << 48) - 1;
  static constexpr UtcTime kMaxTimestamp = UtcTime::fromMicroseconds(static_cast<int64_t>(kMaxUnixMs * 1000 + 999));

  // Generates an RFC 9562 UUIDv7 as a standard `Uuid`:
  //   [48-bit big-endian Unix ms][4-bit ver = 7][12-bit sub-ms fraction][2-bit RFC variant = 0b10][62-bit CSPRNG]
  // Sub-millisecond microseconds (0..999) are mapped into the 12-bit `rand_a` field per RFC 9562 §6.2 Method 3
  // (~0.244 us resolution) so IDs minted in the same millisecond sort in microsecond order.
  // Timestamps outside [0, kMaxTimestamp] are clamped.
  static Uuid generate(UtcTime time);
  static Uuid generate() { return generate(UtcTime::now()); }

  // True iff `uuid` carries RFC 9562 version 7 (`data[6] >> 4 == 7`) and the RFC variant (`(data[8] & 0xC0) == 0x80`).
  static constexpr bool isValid(const Uuid &uuid) noexcept {
    return (uuid.data[6] >> 4) == 7 && (uuid.data[8] & 0xC0) == 0x80;
  }

  // Extracts the standard RFC 9562 48-bit Unix millisecond timestamp (aligned with `boost::uuids::uuid::timestamp_v7`).
  // Fails with `StatusCode::kInvalidArg` when `!isValid(uuid)`.
  static Result<uint64_t> unixMs(const Uuid &uuid);

  // Same 48-bit RFC 9562 millisecond timestamp wrapped as a `UtcTime`.
  // Fails with `StatusCode::kInvalidArg` when `!isValid(uuid)`.
  static Result<UtcTime> timestamp(const Uuid &uuid);
};

// Per-instance monotonic RFC 9562 UUIDv7 generator (no global state).
// While below the 48-bit millisecond ceiling (`UuidV7::kMaxUnixMs`, year 10889), each call atomically claims a
// strictly increasing 60-bit tick (`(ms << 12) | sub_ms_12bit`), so sequential calls (including rapid sub-us bursts
// and backward clock jumps) strictly satisfy `u1 < u2` and concurrent calls never share a tick. Once saturated at the
// ceiling, calls clamp to the maximum tick and rely solely on the 62-bit random tail without monotonicity.
class UuidV7Generator {
 public:
  Uuid operator()() { return next(UtcTime::now()); }
  Uuid next(UtcTime now);

 private:
  static constexpr uint64_t kNoTick = UINT64_MAX;
  std::atomic<uint64_t> lastTick_{kNoTick};
};

}  // namespace hf3fs
