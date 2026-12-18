#include "FuseBdi.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <folly/Conv.h>
#include <folly/FileUtil.h>
#include <folly/String.h>
#include <folly/logging/xlog.h>
#include <unistd.h>
#include <vector>

namespace hf3fs::fuse {
namespace {

// mountinfo escapes space, tab, newline and backslash as \ooo.
std::string unescapeMountinfo(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 3 < s.size()) {
      auto oct = s.substr(i + 1, 3);
      if (std::all_of(oct.begin(), oct.end(), [](char c) { return c >= '0' && c <= '7'; })) {
        out.push_back(static_cast<char>((oct[0] - '0') * 64 + (oct[1] - '0') * 8 + (oct[2] - '0')));
        i += 3;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

std::optional<uint64_t> readU64(const std::string &path) {
  std::string content;
  if (!folly::readFile(path.c_str(), content)) {
    return std::nullopt;
  }
  try {
    return folly::to<uint64_t>(folly::trimWhitespace(content));
  } catch (...) {
    return std::nullopt;
  }
}

}  // namespace

std::optional<std::string> findMountDevice(std::string_view mountinfo, std::string_view mountpoint) {
  std::optional<std::string> device;
  std::vector<std::string_view> lines;
  folly::split('\n', mountinfo, lines);
  for (auto line : lines) {
    // id parent maj:min root mountpoint ...
    std::vector<std::string_view> fields;
    folly::split(' ', line, fields);
    if (fields.size() < 5) {
      continue;
    }
    if (unescapeMountinfo(fields[4]) == mountpoint) {
      // a later line is mounted on top of an earlier one
      device = std::string(fields[2]);
    }
  }
  return device;
}

void setBdiMinDirtyBytes(const std::string &mountpoint,
                         uint64_t bytes,
                         const std::string &mountinfoPath,
                         const std::string &bdiRoot) {
  if (bytes == 0) {
    return;
  }

  // Not stat(mountpoint): this runs before the session loop, so a FUSE request would never be answered.
  std::string mountinfo;
  if (!folly::readFile(mountinfoPath.c_str(), mountinfo)) {
    XLOGF(ERR, "BDI min dirty: read {} failed: {}", mountinfoPath, folly::errnoStr(errno));
    return;
  }
  auto device = findMountDevice(mountinfo, mountpoint);
  if (!device) {
    XLOGF(ERR, "BDI min dirty: mount {} not found in {}", mountpoint, mountinfoPath);
    return;
  }

  auto dir = fmt::format("{}/{}", bdiRoot, *device);
  auto target = bytes;
  // The kernel rejects a min above max; both are stored as rounded ratios, so stay well below max.
  if (auto maxBytes = readU64(dir + "/max_bytes"); maxBytes && *maxBytes / 2 < target) {
    target = *maxBytes / 2;
  }

  auto path = dir + "/min_bytes";
  auto value = std::to_string(target);
  int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    XLOGF(ERR, "BDI min dirty: open {} failed: {}", path, folly::errnoStr(errno));
    return;
  }
  auto written = folly::writeFull(fd, value.data(), value.size());
  auto writeErrno = errno;
  ::close(fd);
  if (written != static_cast<ssize_t>(value.size())) {
    XLOGF(ERR, "BDI min dirty: write {} to {} failed: {}", value, path, folly::errnoStr(writeErrno));
    return;
  }

  // the kernel stores a ratio of the current dirty limit, so the value read back is rounded
  auto applied = readU64(path);
  XLOGF(INFO,
        "BDI min dirty: {} (bdi {}) min_bytes requested {} applied {}",
        mountpoint,
        *device,
        target,
        applied ? std::to_string(*applied) : std::string("unknown"));
}

}  // namespace hf3fs::fuse
