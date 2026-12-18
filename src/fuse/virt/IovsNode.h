#pragma once

#include <optional>

#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

// /3fs-virt/iovs: shared memory iov / io ring registration
class IovsNode : public VirtNode {
 public:
  CoTryTask<VirtAttrs> lookup(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) override;
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtEntries> list(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtAttrs> symlink(meta::InodeId parent,
                               const std::string &link,
                               const std::string &name,
                               const meta::UserInfo &userInfo,
                               const VirtCaller &caller) override;
  CoTryTask<void> unlink(meta::InodeId parent, const std::string &name, const meta::UserInfo &userInfo) override;
  CoTryTask<std::unique_ptr<VirtFileHandle>> open(meta::InodeId ino, int flags, const meta::UserInfo &ui) override;
  CoTryTask<void> ioctl(VirtFileHandle &fh, unsigned int cmd, std::span<const char> input) override;
  CoTryTask<unsigned> poll(VirtFileHandle &fh, std::function<int()> notify) override;
  CoTask<void> opendir(DirHandle &dh) override;
  CoTask<void> releasedir(DirHandle &dh) override;

 private:
  // the dynamic entries this dir serves: the submit-ios semaphores and the
  // registered iovs
  std::optional<Result<VirtAttrs>> dynEntry(meta::InodeId ino, const meta::UserInfo &ui);
};
}  // namespace hf3fs::fuse
