#pragma once

#include <folly/Synchronized.h>
#include <unordered_map>

#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

// a path on this mount resolved against the meta service: the server-side
// parent dir inode + the final component's name
struct NameInode {
  std::string name;
  meta::Inode inode;
};

#ifndef FUSE_READ_ONLY
// resolve an absolute path on this mount (under the mount point or the
// remount prefix) to its server-side parent dir + entry name. shared by
// rm-rf and the mv: symlink command in AsyncFuse.cc
CoTask<Result<NameInode>> extractServerDirPath(const char *link, const meta::UserInfo &userInfo);
#endif

// /3fs-virt/rm-rf for removing dirs directly without removing dir entries first
class RmRfNode : public VirtNode {
 public:
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtAttrs> symlink(meta::InodeId parent,
                               const std::string &link,
                               const std::string &name,
                               const meta::UserInfo &userInfo,
                               const VirtCaller &caller) override;
  CoTryTask<void> renameInto(meta::InodeId srcParent,
                             const std::string &srcName,
                             const std::string &dstName,
                             const meta::UserInfo &userInfo) override;
  CoTask<void> forget(meta::InodeId ino, uint64_t n) override;
  bool isRmRf() const override { return true; }

 private:
  // The one-shot reply symlinks handed to the kernel, kept until the kernel
  // forgets them: their link text exists nowhere else (the id only encodes
  // the removed entry's parent), so a getattr/readlink arriving while the
  // kernel still holds the inode is answered from here. Ids collide for
  // removals under the same parent dir, so entries carry the kernel's
  // lookup count and the latest link text wins. The mv: reply symlink from
  // the normal-parent path is deliberately not recorded (its forgets fall
  // through the clamp below), matching its long-standing throwaway behavior.
  struct OneShot {
    VirtAttrs attrs;
    uint64_t nlookup{0};
  };
  folly::Synchronized<std::unordered_map<meta::InodeId, OneShot>> oneShots_;
};
}  // namespace hf3fs::fuse
