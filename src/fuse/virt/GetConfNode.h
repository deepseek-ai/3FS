#pragma once

#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

// /3fs-virt/get-conf: read config entries as symlinks
class GetConfNode : public VirtNode {
 public:
  CoTryTask<VirtAttrs> lookup(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) override;
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtEntries> list(meta::InodeId ino, const meta::UserInfo &ui) override;
};
}  // namespace hf3fs::fuse
