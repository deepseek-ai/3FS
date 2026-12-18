#pragma once

#define FUSE_USE_VERSION 312
#include <fuse_lowlevel.h>

namespace hf3fs::fuse {

inline bool configureParallelDirops(fuse_conn_info &conn, bool enabled) {
  if (enabled && (conn.capable & FUSE_CAP_PARALLEL_DIROPS)) {
    conn.want |= FUSE_CAP_PARALLEL_DIROPS;
  } else {
    conn.want &= ~FUSE_CAP_PARALLEL_DIROPS;
  }
  return (conn.want & FUSE_CAP_PARALLEL_DIROPS) != 0;
}

// Splice read, splice move and splice write all follow enable_splice. Returns the splice capabilities requested.
inline unsigned configureSplice(fuse_conn_info &conn, bool enabled) {
  constexpr unsigned kSplice = FUSE_CAP_SPLICE_READ | FUSE_CAP_SPLICE_MOVE | FUSE_CAP_SPLICE_WRITE;
  if (enabled) {
    conn.want |= conn.capable & kSplice;
  } else {
    conn.want &= ~kSplice;
  }
  return conn.want & kSplice;
}

}  // namespace hf3fs::fuse
