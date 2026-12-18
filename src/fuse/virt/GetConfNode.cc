#include "fuse/virt/GetConfNode.h"

#include "common/utils/StatusCode.h"
#include "fuse/AsyncFuse.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();
}  // namespace

CoTryTask<VirtAttrs> GetConfNode::lookup(meta::InodeId, const std::string &name, const meta::UserInfo &ui) {
  co_return d.userConfig.lookupConfig(name.c_str(), ui);
}

// conf entries are regenerated per request by statConfig, whether they were
// materialized through get-conf or set-conf (both produce the same canonical
// inode ids)
CoTryTask<VirtAttrs> GetConfNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  if (ino == meta::InodeId::getConf()) {  // the dir this node is exposed as
    co_return makeVirtDir(ino, 0555);
  }
  co_return d.userConfig.statConfig(ino, ui);
}

CoTryTask<VirtEntries> GetConfNode::list(meta::InodeId, const meta::UserInfo &ui) {
  co_return d.userConfig.listConfig(ui);
}

}  // namespace hf3fs::fuse
