#pragma once

#include <cstdint>
#include <string>
#include <sys/types.h>

namespace hf3fs::fuse {
// /proc readers shared by the fuse handlers and the virtual nodes

// the thread group (process) id of a thread; the tid itself if unreadable
pid_t proc_tgid(pid_t tid);

// process start time in clock ticks since boot, field 22 of /proc/<pid>/stat; 0 if unreadable.
// together with the pid it identifies a process incarnation, telling apart reused pids
uint64_t proc_starttime(pid_t pid);

std::string proc_cmdline(pid_t pid);
}  // namespace hf3fs::fuse
