#include "common/utils/UuidV7.h"

#include <cstring>
#include <folly/Random.h>
#include <folly/lang/Bits.h>

namespace hf3fs {
namespace {

// 60-bit monotonic tick: (48-bit unix_ts_ms << 12) | 12-bit sub-ms fraction.
// Incrementing `0xFFF` in the low 12 bits naturally carries into `unix_ts_ms + 1`.
constexpr uint64_t kSubMsBits = 12;
constexpr uint64_t kSubMsMask = (uint64_t{1} << kSubMsBits) - 1;
constexpr uint64_t kMaxTick = (UuidV7::kMaxUnixMs << kSubMsBits) | kSubMsMask;
constexpr uint64_t kMaxClampedUs = UuidV7::kMaxUnixMs * 1000 + 999;
constexpr uint64_t kRfcVariantBit = uint64_t{0x8000'0000'0000'0000};
constexpr uint64_t kRandBMask = uint64_t{0x3FFF'FFFF'FFFF'FFFF};

uint64_t toTick(UtcTime time) noexcept {
  const int64_t rawUs = time.toMicroseconds();
  const uint64_t clampedUs =
      rawUs <= 0 ? 0 : (static_cast<uint64_t>(rawUs) < kMaxClampedUs ? static_cast<uint64_t>(rawUs) : kMaxClampedUs);
  const uint64_t ms = clampedUs / 1000;
  // RFC 9562 §6.2 Method 3: map 0..999 us into 0..4091 (4 or 5 ticks per microsecond) so sub-ms IDs sort in order.
  const uint64_t frac12 = ((clampedUs % 1000) << kSubMsBits) / 1000;
  return (ms << kSubMsBits) | frac12;
}

Uuid makeFromTick(uint64_t tick) {
  const uint64_t ms = tick >> kSubMsBits;
  const uint64_t frac12 = tick & kSubMsMask;
  const uint64_t high64 = (ms << 16) | (uint64_t{0x7} << 12) | frac12;
  const uint64_t low64 = (folly::Random::secureRandom<uint64_t>() & kRandBMask) | kRfcVariantBit;

  const uint64_t beHigh = folly::Endian::big(high64);
  const uint64_t beLow = folly::Endian::big(low64);
  Uuid uuid;
  std::memcpy(uuid.data, &beHigh, sizeof(beHigh));
  std::memcpy(uuid.data + sizeof(beHigh), &beLow, sizeof(beLow));
  return uuid;
}

}  // namespace

Uuid UuidV7::generate(UtcTime time) { return makeFromTick(toTick(time)); }

Result<uint64_t> UuidV7::unixMs(const Uuid &uuid) {
  if (!isValid(uuid)) {
    return makeError(StatusCode::kInvalidArg, "Not an RFC 9562 version 7 UUID");
  }
  uint64_t beHigh = 0;
  std::memcpy(&beHigh, uuid.data, sizeof(beHigh));
  return folly::Endian::big(beHigh) >> 16;
}

Result<UtcTime> UuidV7::timestamp(const Uuid &uuid) {
  auto ms = unixMs(uuid);
  RETURN_ON_ERROR(ms);
  return UtcTime::fromMicroseconds(static_cast<int64_t>(*ms * 1000));
}

Uuid UuidV7Generator::next(UtcTime now) {
  const uint64_t tick = toTick(now);
  uint64_t prev = lastTick_.load(std::memory_order_relaxed);
  while (true) {
    uint64_t chosen = tick;
    if (prev != kNoTick && chosen <= prev) {
      chosen = prev < kMaxTick ? prev + 1 : kMaxTick;
    }
    if (lastTick_.compare_exchange_weak(prev, chosen, std::memory_order_relaxed)) {
      return makeFromTick(chosen);
    }
  }
}

}  // namespace hf3fs
