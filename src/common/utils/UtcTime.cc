#include <common/utils/UtcTime.h>
#include <ctime>
#include <iomanip>

namespace hf3fs {
UtcTime UtcClock::now() noexcept {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  int64_t val = static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
  return UtcTime::fromMicroseconds(val);
}

std::time_t UtcClock::to_time_t(const UtcTime &t) noexcept {
  return std::time_t(std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count());
}

std::time_t UtcClock::secondsSinceEpoch() noexcept { return to_time_t(now()); }

UtcTime UtcTime::now() noexcept { return UtcClock::now(); }

BootClock::time_point BootClock::now() noexcept {
  struct timespec ts {};
  // CLOCK_BOOTTIME cannot fail on Linux; keep this noexcept like UtcClock::now().
  clock_gettime(CLOCK_BOOTTIME, &ts);
  return time_point(duration(static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec));
}

std::string UtcTime::serdeToReadable() const {
  auto ms = toMicroseconds() / 1000;
  auto ret = fmt::format("{:%Y-%m-%d %H:%M:%S}.{:03d}", fmt::localtime(ms / 1000), ms % 1000);
  return ret;
}

Result<UtcTime> UtcTime::serdeFromReadable(std::string_view str) {
  std::tm tm = {};
  uint32_t ms = 0;
  std::istringstream ss(std::string{str});
  ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S.") >> ms;

  if (ss.fail()) {
    if (str == "N/A") {
      return UtcTime::fromMicroseconds(0);
    }
    return makeError(StatusCode::kInvalidArg, fmt::format("invalid UTC string: {}", str));
  }

  // serdeToReadable() formats with fmt::localtime, so parse as local time and
  // let mktime determine whether DST is in effect for the given timestamp.
  tm.tm_isdst = -1;
  std::time_t tt = std::mktime(&tm);
  if (tt == std::time_t(-1)) {
    return makeError(StatusCode::kInvalidArg, fmt::format("invalid UTC string: {}", str));
  }
  return UtcTime::fromMicroseconds(1000000l * tt + 1000 * ms);
}

std::string UtcTime::YmdHMS() const {
  if (toMicroseconds() == 0) return "N/A";
  return fmt::format("{:%Y-%m-%d %H:%M:%S}", *this);
}

bool UtcTime::isZero() const { return *this == UtcTime{}; }

}  // namespace hf3fs
