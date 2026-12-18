#pragma once

#include "fuse/virt/BlobPortalDirNode.h"

namespace hf3fs::fuse {

// CREATE allocates a private session; only its first FSYNC attempts deletion.
class BlobDeleteNode : public BlobPortalDirNode {
 public:
  static constexpr std::string_view kName = ".hf3fs_delete";
  BlobDeleteNode()
      : BlobPortalDirNode(meta::InodeId::VirtTag::kBlobDelete) {}
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<void> sync(VirtFileHandle &fh, bool isFsync, uint64_t lockOwner) override;
  CoTask<void> release(meta::InodeId ino, VirtFileHandle &fh) override;
  CoTask<void> forget(meta::InodeId ino, uint64_t n) override;

 private:
  CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> createSession(const meta::Inode &dir,
                                                                                 const std::string &name,
                                                                                 int flags,
                                                                                 const meta::UserInfo &ui) override;
  CoTryTask<void> commit(BlobDeleteFileHandle &fh);
  BlobDeleteSessionTable entries_;
};
}  // namespace hf3fs::fuse
