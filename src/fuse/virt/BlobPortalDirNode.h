#pragma once

#include "fuse/BlobDir.h"

namespace hf3fs::fuse {

// Common directory lifecycle for blob operation portals. Child LOOKUP remains
// ENOENT; CREATE returns a private file served by the concrete operation node.
class BlobPortalDirNode : public VirtNode {
 public:
  explicit BlobPortalDirNode(meta::InodeId::VirtTag tag)
      : dirs_(tag) {}
  VirtAttrs bind(const meta::Inode &dir);
  meta::InodeId vino(meta::InodeId dir) const { return dirs_.vino(dir); }
  bool updateAcl(const meta::Inode &dir, SteadyTime requestedAt) { return dirs_.updateAcl(dir, requestedAt); }
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtEntries> list(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> create(meta::InodeId parent,
                                                                          const std::string &name,
                                                                          mode_t mode,
                                                                          int flags,
                                                                          const meta::UserInfo &ui) final;
  CoTask<void> forget(meta::InodeId ino, uint64_t n) override;
  CoTask<void> opendir(DirHandle &dh) override;
  CoTask<void> releasedir(DirHandle &dh) override;

 protected:
  virtual CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> createSession(const meta::Inode &dir,
                                                                                         const std::string &name,
                                                                                         int flags,
                                                                                         const meta::UserInfo &ui) = 0;

 private:
  CoTryTask<std::shared_ptr<const meta::Inode>> directory(meta::InodeId ino, const meta::UserInfo &ui);
  VirtAttrs directoryAttrs(const meta::Inode &dir) const;
  BlobPortalTable dirs_;
};
}  // namespace hf3fs::fuse
