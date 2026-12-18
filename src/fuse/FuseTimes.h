#pragma once

#include <cstdint>
#include <ctime>
#include <fcntl.h>

#include "common/utils/UtcTime.h"
#include "fbs/meta/Schema.h"

namespace hf3fs::fuse {

// Floor, so that a time before 1970 keeps tv_nsec in [0, 1s).
inline void setTime(timespec &t, const UtcTime &ut) {
  auto us = ut.toMicroseconds();
  auto rem = us % 1'000'000;
  t.tv_sec = us / 1'000'000 - (rem < 0);
  t.tv_nsec = (rem < 0 ? rem + 1'000'000 : rem) * 1000;
}

// An explicit utimens time: floored to 1us and saturated to the range meta accepts, computed without
// going through int64 nanoseconds. A time that lands on the UTIME_NOW sentinel takes the next lower one.
inline UtcTime explicitTime(const timespec &t) {
  constexpr int64_t kMaxUs = int64_t(1) << 62;
  constexpr int64_t kMaxSec = kMaxUs / 1'000'000;
  auto us = t.tv_sec >= kMaxSec    ? kMaxUs
            : t.tv_sec <= -kMaxSec ? -kMaxUs
                                   : int64_t(t.tv_sec) * 1'000'000 + t.tv_nsec / 1000;
  if (UtcTime::fromMicroseconds(us) == SETATTR_TIME_NOW) {
    --us;
  }
  return UtcTime::fromMicroseconds(us);
}

// The kernel installs a CREATE reply without checking attr_version, possibly after a commit that the
// reply predates invalidated the cache. Only an inode this request created is unreachable until the
// install, so only such a reply may be cached: O_EXCL, or O_TRUNC with write access that meta did not
// have to truncate. Meta reports needTruncate only for write opens, so O_TRUNC|O_RDONLY proves nothing.
inline bool createdByRequest(int flags, bool needTruncate) {
  return (flags & O_EXCL) || ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY && !needTruncate);
}

}  // namespace hf3fs::fuse
