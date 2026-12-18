#include "fuse/virt/BlobUsrbioNode.h"

#include <fcntl.h>

#include "common/utils/StatusCode.h"
#include "fuse/AsyncFuse.h"
#include "fuse/virt/BlobDirNode.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();

// Counts the open in the directory's userOpens: a ring may address a directory only
// while its user holds the control file open, which the kernel reached by path.
struct BlobUsrbioHandle : VirtFileHandle {
  std::shared_ptr<RcInode> dir;
  std::shared_ptr<void> userOpen;  // in dir->userOpens, released before dir
};
}  // namespace

VirtAttrs BlobUsrbioNode::attrs(const meta::Inode &dir) {
  VirtAttrs attrs;
  attrs.id = meta::InodeId::blobUsrbio(dir.id);
  attrs.mode = S_IFREG | permissions(dir.acl);
  attrs.uid = dir.acl.uid.toUnderType();
  attrs.gid = dir.acl.gid.toUnderType();
  return attrs;
}

CoTryTask<VirtAttrs> BlobUsrbioNode::getattr(meta::InodeId ino, const meta::UserInfo &) {
  auto dir = co_await blobDirInode(dirOf(ino));
  CO_RETURN_ON_ERROR(dir);
  co_return attrs(*dir);
}

CoTryTask<std::unique_ptr<VirtFileHandle>> BlobUsrbioNode::open(meta::InodeId ino,
                                                                int flags,
                                                                const meta::UserInfo &ui) {
  if (!d.blobDirActive()) {
    co_return makeError(MetaCode::kNotFound, "blob directory support is disabled");
  }
  if (flags & (O_TRUNC | O_APPEND)) {
    co_return makeError(StatusCode::kInvalidArg, "the blob usrbio control file takes no truncate or append");
  }
  meta::AccessType access = meta::AccessType::EXEC;
  if ((flags & O_ACCMODE) != O_RDONLY) {
#ifdef FUSE_READ_ONLY
    co_return makeError(StatusCode::kReadOnlyMode, "read-only fuse build");
#else
    if (d.userConfig.readonly(ui)) {
      co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
    }
    access = meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC);
#endif
  }
  auto handle = std::make_unique<BlobUsrbioHandle>();
  auto dir = co_await blobDirInode(dirOf(ino), true, &handle->dir);
  CO_RETURN_ON_ERROR(dir);
  CO_RETURN_ON_ERROR(d.checkBlobAcl(dir->acl, ui, access));
  handle->userOpen = handle->dir->userOpens.open(ui.uid, flags);
  co_return handle;
}

}  // namespace hf3fs::fuse
