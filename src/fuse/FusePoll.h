#pragma once

#include <poll.h>

#include "fbs/meta/Common.h"
#define FUSE_USE_VERSION 312
#include "fuse_lowlevel.h"

namespace hf3fs::fuse {
inline bool replyDefaultPoll(fuse_req_t req, meta::InodeId ino) {
  if (ino == meta::InodeId::iorPoll()) return false;
  // Virtual directories carry DirHandle, not FileHandle. ENOSYS would disable
  // polling for the entire mount, including IOR descriptors.
  fuse_reply_poll(req, POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
  return true;
}
}  // namespace hf3fs::fuse
