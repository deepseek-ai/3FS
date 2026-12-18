#pragma once

#include "fuse/virt/BlobPortalDirNode.h"

namespace hf3fs::fuse {

class BlobPutDirNode : public BlobPortalDirNode {
 public:
  static constexpr std::string_view kName = ".hf3fs_put";
  BlobPutDirNode()
      : BlobPortalDirNode(meta::InodeId::VirtTag::kBlobAtomicPut) {}

 private:
  CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> createSession(const meta::Inode &dir,
                                                                                 const std::string &name,
                                                                                 int flags,
                                                                                 const meta::UserInfo &ui) override;
};
}  // namespace hf3fs::fuse
