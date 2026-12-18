#pragma once

#include <chrono>
#include <cstdint>
#include <fmt/chrono.h>
#include <folly/Math.h>
#include <folly/io/async/HHWheelTimer.h>
#include <limits>

#include "common/utils/Duration.h"

namespace hf3fs {
class UtcTime;
// UtcClock is similar to std::chrono::system_clock except that it's based on UTC.
// UtcClock only provides microsecond-level timestamps.
class UtcClock {
 public:
  using rep = int64_t;
  using period = std::ratio<1, 1000000>;
  using duration = std::chrono::duration<rep, period>;
  using time_point = UtcTime;
  static constexpr bool is_steady = false;

  static time_point now() noexcept;

  static std::time_t secondsSinceEpoch() noexcept;

  static std::time_t to_time_t(const time_point &t) noexcept;
};

class UtcTime : public std::chrono::time_point<UtcClock> {
  using Base = std::chrono::time_point<UtcClock>;

 public:
  using Base::Base;
  using is_serde_copyable = void;
  constexpr UtcTime()
      : Base(std::chrono::microseconds(0)) {}
  constexpr UtcTime(const Base &base)
      : Base(base) {}

  static constexpr UtcTime from(std::chrono::microseconds us) { return UtcTime(us); }
  static constexpr UtcTime fromMicroseconds(int64_t us) { return UtcTime(std::chrono::microseconds(us)); }
  constexpr int64_t toMicroseconds() const {
    return std::chrono::duration_cast<std::chrono::microseconds>(time_since_epoch()).count();
  }

  static constexpr UtcTime fromSeconds(int64_t secs) { return UtcTime(std::chrono::seconds(secs)); }
  constexpr int64_t toSeconds() const {
    return std::chrono::duration_cast<std::chrono::seconds>(time_since_epoch()).count();
  }

  // Floor, also before 1970: the greatest multiple of gran not above this time, or the next one up
  // where that multiple is below the int64 range.
  UtcTime castGranularity(Duration gran) const {
    auto us = toMicroseconds();
    auto res = std::max((int64_t)1, gran.asUs().count());
    auto t = us - us % res;
    return UtcTime::fromMicroseconds(t > us && t >= std::numeric_limits<int64_t>::min() + res ? t - res : t);
  }

  static UtcTime now() noexcept;

  std::string serdeToReadable() const;

  static Result<UtcTime> serdeFromReadable(std::string_view str);

  std::string YmdHMS() const;

  bool isZero() const;

  auto operator+(Duration time) const { return fromMicroseconds(toMicroseconds() + time.asUs().count()); }
  auto operator-(Duration time) const { return fromMicroseconds(toMicroseconds() - time.asUs().count()); }
};

using SteadyClock = std::chrono::steady_clock;
using SteadyTime = SteadyClock::time_point;

// Monotonic clock backed by CLOCK_BOOTTIME: unlike SteadyClock it keeps counting
// while the system is suspended, so a timeout cannot be extended by suspending.
// Use it for deadlines shared between processes.
class BootClock {
 public:
  using rep = int64_t;
  using period = std::nano;
  using duration = std::chrono::nanoseconds;
  using time_point = std::chrono::time_point<BootClock, duration>;
  static constexpr bool is_steady = true;

  static time_point now() noexcept;
};

using BootTime = BootClock::time_point;
}  // namespace hf3fs

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::UtcTime> : formatter<std::tm> {
  FMT_CONSTEXPR formatter() { this->format_str = "%F %T"; }

  template <typename FormatContext>
  auto format(hf3fs::UtcTime val, FormatContext &ctx) const -> decltype(ctx.out()) {
    return formatter<std::tm>::format(localtime(hf3fs::UtcClock::to_time_t(val)), ctx);
  }
};

FMT_END_NAMESPACE
