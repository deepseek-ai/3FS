#include "fuse/virt/BlobPutDirNode.h"

#include "fuse/virt/BlobDirNode.h"

namespace hf3fs::fuse {
CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>>
BlobPutDirNode::createSession(const meta::Inode &dir, const std::string &name, int flags, const meta::UserInfo &ui) {
  co_return co_await BlobDirNode::createPut(dir, name, flags, ui, BlobPutContext::Origin::AtomicPut);
}
}  // namespace hf3fs::fuse
