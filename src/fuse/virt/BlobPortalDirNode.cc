#include "fuse/virt/BlobPortalDirNode.h"

#include "fuse/AsyncFuse.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();
}

VirtAttrs BlobPortalDirNode::directoryAttrs(const meta::Inode &dir) const {
  auto attrs = makeVirtDir(vino(dir.id), dir.acl.perm.toUnderType() & ALLPERMS);
  attrs.uid = dir.acl.uid.toUnderType();
  attrs.gid = dir.acl.gid.toUnderType();
  return attrs;
}

VirtAttrs BlobPortalDirNode::bind(const meta::Inode &dir) { return directoryAttrs(*dirs_.bind(dir)); }

CoTryTask<std::shared_ptr<const meta::Inode>> BlobPortalDirNode::directory(meta::InodeId ino,
                                                                           const meta::UserInfo &ui) {
  auto dir = dirs_.get(ino);
  if (!dir) {
    co_return makeError(MetaCode::kNotFound, "blob portal directory forgotten");
  }
  // Reuse the liveness stat to refresh ACLs even when only a virtual dirfd
  // remains. Reacquire the snapshot after the observation updates the table.
  CO_RETURN_ON_ERROR(co_await d.ensureBlobDirAlive(dir->id, ui));
  dir = dirs_.get(ino);
  if (!dir) {
    co_return makeError(MetaCode::kNotFound, "blob portal directory forgotten");
  }
  co_return dir;
}

CoTryTask<VirtAttrs> BlobPortalDirNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  auto dir = co_await directory(ino, ui);
  CO_RETURN_ON_ERROR(dir);
  co_return directoryAttrs(**dir);
}

CoTryTask<VirtEntries> BlobPortalDirNode::list(meta::InodeId ino, const meta::UserInfo &ui) {
  auto dir = co_await directory(ino, ui);
  CO_RETURN_ON_ERROR(dir);
  CO_RETURN_ON_ERROR(d.checkBlobAcl((*dir)->acl, ui, meta::AccessType::READ));
  co_return std::make_shared<std::vector<VirtEntry>>();
}

CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> BlobPortalDirNode::create(meta::InodeId parent,
                                                                                           const std::string &name,
                                                                                           mode_t,
                                                                                           int flags,
                                                                                           const meta::UserInfo &ui) {
  auto dir = co_await directory(parent, ui);
  CO_RETURN_ON_ERROR(dir);
  co_return co_await createSession(**dir, name, flags, ui);
}

CoTask<void> BlobPortalDirNode::forget(meta::InodeId ino, uint64_t n) {
  dirs_.release(ino, n);
  co_return;
}

CoTask<void> BlobPortalDirNode::opendir(DirHandle &dh) {
  // The kernel still owns a lookup credit while OPENDIR is in flight.
  dirs_.get(dh.ino, true);
  co_return;
}

CoTask<void> BlobPortalDirNode::releasedir(DirHandle &dh) {
  dirs_.release(dh.ino, 1);
  co_return;
}
}  // namespace hf3fs::fuse
