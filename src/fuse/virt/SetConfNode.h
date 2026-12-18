#pragma once

#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

// /3fs-virt/set-conf: set config by creating symlinks. the created entries
// are canonical get-conf ids (tag kGetConf), so GetConfNode serves them
class SetConfNode : public VirtNode {
 public:
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtAttrs> symlink(meta::InodeId parent,
                               const std::string &link,
                               const std::string &name,
                               const meta::UserInfo &userInfo,
                               const VirtCaller &caller) override;
};
}  // namespace hf3fs::fuse
