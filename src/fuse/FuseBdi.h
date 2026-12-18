#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace hf3fs::fuse {

// "maj:min" of the topmost mount at `mountpoint` in /proc/<pid>/mountinfo content.
std::optional<std::string> findMountDevice(std::string_view mountinfo, std::string_view mountpoint);

// Gives the mount's BDI a minimum dirty page share (sysfs min_bytes), clamped to half the BDI's max_bytes;
// 0 leaves the kernel default. Failures (no permission, read-only /sys, old kernel) are logged and
// otherwise ignored.
//
// Why: FUSE BDIs are strictlimit, so writers are throttled by the per-BDI threshold alone, which the
// kernel derives from the BDI's share of recent writeback completions. A mount that writes little gets
// a share of 0 (on many-core hosts also from per-cpu counter error), every dirtied page then triggers
// writeback of a page or two, and mmap/writeback-cache writers wait for that page's writeback. A
// non-zero minimum keeps a usable threshold; newer kernels add a similar floor in __wb_calc_thresh.
void setBdiMinDirtyBytes(const std::string &mountpoint,
                         uint64_t bytes,
                         const std::string &mountinfoPath = "/proc/self/mountinfo",
                         const std::string &bdiRoot = "/sys/class/bdi");

}  // namespace hf3fs::fuse
