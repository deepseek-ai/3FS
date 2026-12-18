#pragma once

#include <fcntl.h>

namespace hf3fs::fuse {

inline bool shouldDisableFlushOnClose(int open_flags) {
  // A read-only access mode can still request creation or truncation.
  return (open_flags & O_ACCMODE) == O_RDONLY && !(open_flags & (O_CREAT | O_EXCL | O_TRUNC | O_APPEND));
}

}  // namespace hf3fs::fuse
