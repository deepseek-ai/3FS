#pragma once

#include <cstdint>
#include <string_view>

#include "common/monitor/Recorder.h"

namespace hf3fs::fuse {

// Removal-type commands (ioctl move/remove, 3fs-virt/rm-rf) can run for a long
// time in meta and, for most of them, wait for a dentry invalidation before the
// reply. `fuse.removal.current` counts commands that have not replied yet, so a
// command stuck anywhere before its reply stays visible; the latencies cover the
// whole command up to the reply, including the notifier stage.
// A guard destroyed without a report counts as a failure.
using RemovalGuard = monitor::OperationRecorder::Guard;

[[nodiscard]] RemovalGuard recordRemoval(std::string_view kind, uint32_t uid);

}  // namespace hf3fs::fuse
