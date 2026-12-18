#include "fuse/virt/SetConfNode.h"

#include "fuse/AsyncFuse.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();
}

CoTryTask<VirtAttrs> SetConfNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  if (ino == meta::InodeId::setConf()) {  // the dir this node is exposed as
    co_return makeVirtDir(ino, 0777);
  }
  co_return co_await VirtNode::getattr(ino, ui);
}

CoTryTask<VirtAttrs> SetConfNode::symlink(meta::InodeId,
                                          const std::string &link,
                                          const std::string &name,
                                          const meta::UserInfo &userInfo,
                                          const VirtCaller &) {
  auto attrs = d.userConfig.setConfig(name.c_str(), link.c_str(), userInfo);
  CO_RETURN_ON_ERROR(attrs);
  // Setting a config is a command, not a persistent directory entry. Force
  // the next symlink to revalidate the name through lookup (which returns
  // ENOENT), so consecutive updates do not fail with a cached EEXIST.
  attrs->entryTimeout = 0.0;
  co_return attrs;
}

}  // namespace hf3fs::fuse
