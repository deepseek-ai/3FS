#pragma once

#include "AsyncFuse.h"
#include "FuseClients.h"

namespace hf3fs::fuse {
const fuse_lowlevel_ops &getFuseOps();
}  // namespace hf3fs::fuse
