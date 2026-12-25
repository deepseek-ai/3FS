#include "fuse/IovFdRegister.h"

#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <fmt/format.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <system_error>

#include "common/utils/StatusCode.h"

namespace hf3fs::fuse {
namespace {
std::optional<int> parseFdNum(std::string_view s) {
  int fd = -1;
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), fd);
  if (ec != std::errc{} || end != s.data() + s.size() || fd < 0) {
    return std::nullopt;
  }
  return fd;
}
}  // namespace

std::optional<Result<IovFdTarget>> parseIovFdTarget(std::string_view target) {
  if (!target.starts_with(kIovFdTargetPrefix)) {
    return std::nullopt;
  }
  auto rest = target.substr(kIovFdTargetPrefix.size());
  auto comma = rest.find(',');
  auto mem = parseFdNum(rest.substr(0, comma));
  std::optional<int> doorbell = -1;
  if (comma != std::string_view::npos) {
    doorbell = parseFdNum(rest.substr(comma + 1));
  }
  if (!mem || !doorbell) {
    return makeError(StatusCode::kInvalidArg, fmt::format("malformed fd registration target '{}'", target));
  }
  return IovFdTarget{*mem, *doorbell};
}

Result<folly::File> openCallerFd(pid_t tgid, pid_t tid, int fd, int flags) {
  if (tgid <= 0 || tid <= 0) {
    return makeError(StatusCode::kNotSupported, "registering process is not visible in the daemon's pid namespace");
  }
  // the calling thread's own table: it is the one that just created the fd, and
  // it stays reachable even if the thread group leader has exited
  auto path = fmt::format("/proc/{}/task/{}/fd/{}", tgid, tid, fd);
  int res = ::open(path.c_str(), flags | O_CLOEXEC);
  if (res < 0) {
    return makeError(StatusCode::kNotSupported, fmt::format("open {} failed: {}", path, strerror(errno)));
  }
  return folly::File(res, true);
}

namespace {
// the attached memory must be shared memory: a regular file on tmpfs or
// hugetlbfs (memfd_create(), /dev/shm, a caller-chosen shm_path)
Result<size_t> checkShmFile(int fd, uid_t uid, bool checkOwner, status_code_t errorCode) {
  struct stat st {};
  struct statfs sfs {};
  if (::fstat(fd, &st) < 0 || ::fstatfs(fd, &sfs) < 0) {
    return makeError(errorCode, fmt::format("cannot stat iov memory: {}", strerror(errno)));
  }
  if (!S_ISREG(st.st_mode)) {
    return makeError(errorCode, fmt::format("iov memory is not a regular file, mode {:o}", st.st_mode));
  }
  if (sfs.f_type != TMPFS_MAGIC && sfs.f_type != HUGETLBFS_MAGIC) {
    return makeError(errorCode,
                     fmt::format("iov memory is on file system {:#x}, not tmpfs or hugetlbfs", (uint64_t)sfs.f_type));
  }
  if (checkOwner && st.st_uid != uid) {
    return makeError(errorCode,
                     fmt::format("iov memory is owned by uid {}, not by the registering uid {}", st.st_uid, uid));
  }
  return (size_t)st.st_size;
}
}  // namespace

Result<size_t> checkIovMemory(int fd, uid_t uid) { return checkShmFile(fd, uid, true, StatusCode::kNotSupported); }

Result<size_t> checkPathIovFile(int fd, uid_t uid, bool shared) {
  return checkShmFile(fd, uid, !shared, StatusCode::kInvalidArg);
}

bool removeRegisteredShmFile(const Path &path, uid_t ownerUid) {
  std::error_code ec;
  const auto canonical = boost::filesystem::canonical(path, ec);
  if (ec) {
    return false;
  }
  // resolve first, then judge the file itself: a symlink naming a file on a
  // real filesystem, or another user's shm file, is left in place
  int rawFd = ::open(canonical.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (rawFd < 0) {
    return false;
  }
  folly::File fd(rawFd, true);
  if (!checkShmFile(fd.fd(), ownerUid, true, StatusCode::kInvalidArg)) {
    return false;
  }
  int rawDir = ::open(canonical.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (rawDir < 0) {
    return false;
  }
  folly::File dir(rawDir, true);
  return ::unlinkat(dir.fd(), canonical.filename().c_str(), 0) == 0;
}

Result<std::pair<dev_t, ino_t>> checkIovDoorbell(int fd, uid_t uid) {
  struct stat st {};
  struct statfs sfs {};
  if (::fstat(fd, &st) < 0 || ::fstatfs(fd, &sfs) < 0) {
    return makeError(StatusCode::kNotSupported, fmt::format("cannot stat ior doorbell: {}", strerror(errno)));
  }
  // anonymous pipes only: draining a named fifo the caller can merely write to
  // would steal another reader's data
  if (!S_ISFIFO(st.st_mode) || sfs.f_type != PIPEFS_MAGIC) {
    return makeError(StatusCode::kNotSupported, "ior doorbell is not an anonymous pipe");
  }
  if (st.st_uid != uid) {
    return makeError(StatusCode::kNotSupported,
                     fmt::format("ior doorbell is owned by uid {}, not by the registering uid {}", st.st_uid, uid));
  }
  return std::make_pair(st.st_dev, st.st_ino);
}
}  // namespace hf3fs::fuse
