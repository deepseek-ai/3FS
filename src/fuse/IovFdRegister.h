#pragma once

#include <folly/File.h>
#include <optional>
#include <string_view>
#include <sys/types.h>
#include <utility>

#include "common/utils/Path.h"
#include "common/utils/Result.h"

namespace hf3fs::fuse {
// fd registration: instead of a /dev/shm path both sides must see, an iov
// registration symlink may name its memory by a file descriptor of the
// registering thread, "fd:<n>"; an io ring adds its doorbell pipe, "fd:<n>,<m>".
// The daemon opens them through /proc/<tgid>/task/<tid>/fd while the
// registering symlink() call is in flight. A daemon accepting them lists
// kIovFdRegFeature in the 3fs-virt/iovs/features symlink.
inline constexpr std::string_view kIovFeaturesName = "features";
inline constexpr std::string_view kIovFdRegFeature = "fd-reg";
inline constexpr std::string_view kIovFdTargetPrefix = "fd:";

struct IovFdTarget {
  int memFd = -1;
  int doorbellFd = -1;  // -1 when the target names no doorbell
};

// nullopt for a target that is not an fd registration (a path); kInvalidArg for
// a malformed one
std::optional<Result<IovFdTarget>> parseIovFdTarget(std::string_view target);

// Every failure below is kNotSupported: the registering library then falls
// back to the /dev/shm protocol.

// opens descriptor `fd` of thread `tid` of process `tgid` through /proc
Result<folly::File> openCallerFd(pid_t tgid, pid_t tid, int fd, int flags);

// memory an fd registration may map: a regular file on tmpfs or hugetlbfs
// (memfd_create() and /dev/shm files) owned by `uid`. The daemon reopens the
// caller's descriptor with its own credentials, so the owner check stands in
// for the caller's write permission.
Result<size_t> checkIovMemory(int fd, uid_t uid);

// the same check for a path registration (the legacy /dev/shm protocol, and
// a caller-chosen shm_path: hf3fs_iovcreate2): the daemon opens the named
// file itself, so the opened descriptor is checked in place. Failures are
// kInvalidArg rather than kNotSupported -- there is no other protocol to
// fall back to. A shared registration names the owner's file, so `shared`
// skips the owner check but not the filesystem check.
Result<size_t> checkPathIovFile(int fd, uid_t uid, bool shared);

// removes a path-registered shm file left by a dead owner. Only ever the
// file itself, relative to its canonical parent directory, and only when it
// is a regular tmpfs/hugetlbfs file owned by `ownerUid`; anything else (a
// missing file, another user's file, a file on a real filesystem reached
// directly or through a symlink) is left in place.
bool removeRegisteredShmFile(const Path &path, uid_t ownerUid);

// a doorbell: an anonymous pipe owned by `uid`; returns the pipe's identity
Result<std::pair<dev_t, ino_t>> checkIovDoorbell(int fd, uid_t uid);
}  // namespace hf3fs::fuse
