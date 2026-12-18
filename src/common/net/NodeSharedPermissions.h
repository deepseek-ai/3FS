#pragma once

#include <sys/stat.h>
#include <unistd.h>

namespace hf3fs::net {

inline constexpr mode_t kNodeSharedMode = 0666;

inline bool shouldUpgradeNodeSharedPermissions(uid_t owner, mode_t mode) {
  auto permissions = mode & 07777;
  // A 0022 umask turned the old 0660 creation mode into 0640 for files.
  bool legacyMode = permissions == 0600 || permissions == 0660 || (S_ISREG(mode) && permissions == 0640);
  return owner == 0 && legacyMode && geteuid() == 0;
}

}  // namespace hf3fs::net
