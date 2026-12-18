#include "fuse/virt/VirtTree.h"

#include <memory>
#include <string_view>

#include "common/utils/VersionInfo.h"
#include "fuse/AsyncFuse.h"
#include "fuse/FuseNotify.h"
#include "fuse/virt/BlobDeleteNode.h"
#include "fuse/virt/BlobDirNode.h"
#include "fuse/virt/BlobFileNode.h"
#include "fuse/virt/BlobPutDirNode.h"
#include "fuse/virt/BlobUsrbioNode.h"
#include "fuse/virt/GetConfNode.h"
#include "fuse/virt/IovsNode.h"
#include "fuse/virt/MetaJsonNode.h"
#include "fuse/virt/RmRfNode.h"
#include "fuse/virt/SetConfNode.h"

namespace hf3fs::fuse {

using meta::InodeId;

const std::string virtDir = "3fs-virt";
const meta::Inode virtDirInode =
    meta::Inode{InodeId::virt(),
                meta::InodeData{meta::Directory{InodeId{InodeId::root()}},
                                meta::Acl{flat::Uid{0}, flat::Gid{0}, meta::Permission{0555}}}};

namespace {
// /3fs-virt/version: a fixed symlink to the build version string - the one
// inode this node serves
class VersionNode : public VirtNode {
 public:
  CoTryTask<VirtAttrs> getattr(InodeId ino, const meta::UserInfo &ui) override {
    if (ino == InodeId::fuseVersion()) {
      co_return versionAttrs();
    }
    co_return co_await VirtNode::getattr(ino, ui);
  }

 private:
  static const VirtAttrs &versionAttrs() {
    static const VirtAttrs attrs = [] {
      auto ver = VersionInfo::full();
      constexpr std::string_view prefix = "Version: ";
      if (ver.starts_with(prefix)) {
        ver.remove_prefix(prefix.size());
      }
      return makeVirtSymlink(InodeId::fuseVersion(), std::string(ver), 0444);
    }();
    return attrs;
  }
};
}  // namespace

VirtTree &virtTree() {
  static VirtTree &tree = []() -> VirtTree & {
    auto *t = new VirtTree;
    t->rmRf = t->root.addChild("rm-rf", InodeId::rmRf(), std::make_unique<RmRfNode>());
    t->iovs = t->root.addChild("iovs", InodeId::iovDir(), std::make_unique<IovsNode>());
    t->getConf = t->root.addChild("get-conf", InodeId::getConf(), std::make_unique<GetConfNode>());
    t->setConf = t->root.addChild("set-conf", InodeId::setConf(), std::make_unique<SetConfNode>());
    t->version = t->root.addChild("version", InodeId::fuseVersion(), std::make_unique<VersionNode>());
    t->metaJson = t->root.addChild(
        "meta-json",
        InodeId::metaJson(),
        std::make_unique<MetaJsonNode>([](const meta::UserInfo &user, std::string payload) -> CoTryTask<std::string> {
          auto &clients = AsyncFuse::getFuseClientsInstance();
          bool readonly = clients.userConfig.readonly(user);
#ifdef FUSE_READ_ONLY
          readonly = true;
#endif
          auto result = co_await clients.metaClient->jsonRequest(user,
                                                                 std::move(payload),
                                                                 readonly,
                                                                 meta::JsonReq::kMaxResponseSize);
          CO_RETURN_ON_ERROR(result);
          for (auto target : result->invalidatedInodes) {
            if (!target.isVirt()) notify_inval_inode(target);
          }
          co_return std::move(result->payload);
        }));
    t->blobDir = std::make_unique<BlobDirNode>();
    t->blobFile = std::make_unique<BlobFileNode>();
    t->blobAtomicPut = std::make_unique<BlobPutDirNode>();
    t->blobDelete = std::make_unique<BlobDeleteNode>();
    t->blobUsrbio = std::make_unique<BlobUsrbioNode>();
    return *t;
  }();
  return tree;
}

VirtNode *virtNodeOf(InodeId ino) {
  auto &t = virtTree();
  switch (ino.virtTag()) {
    case InodeId::VirtTag::kRoot:
      return &t.root;
    case InodeId::VirtTag::kRmRf:  // the dir + the rm-rf/mv one-shot reply symlinks
      return t.rmRf;
    case InodeId::VirtTag::kIov:
      return t.iovs;
    case InodeId::VirtTag::kGetConf:  // conf entries, whether looked up or created via set-conf
      return t.getConf;
    case InodeId::VirtTag::kSetConf:
      return t.setConf;
    case InodeId::VirtTag::kMetaJson:
      return t.metaJson;
    case InodeId::VirtTag::kVersion:
      return t.version;
    case InodeId::VirtTag::kBlob:  // blob entry vinos
      return t.blobFile.get();
    case InodeId::VirtTag::kBlobAtomicPut:
      return t.blobAtomicPut.get();
    case InodeId::VirtTag::kBlobDelete:
      return t.blobDelete.get();
    case InodeId::VirtTag::kBlobUsrbio:
      return t.blobUsrbio.get();
    default:
      return nullptr;
  }
}

VirtNode *virtNodeOfInode(const meta::Inode &inode) {
  // the fuse-side gate (blob_dir.enable AND negotiated ATOMIC_O_TRUNC):
  // when off, no new content dispatch hits - blob dirs browse as empty
  // normal dirs; entry vinos the kernel already holds keep serving through
  // the tag dispatch above until their caches expire
  if (inode.isBlobDir() && AsyncFuse::getFuseClientsInstance().blobDirActive()) {
    return virtTree().blobDir.get();
  }
  return nullptr;
}

}  // namespace hf3fs::fuse
