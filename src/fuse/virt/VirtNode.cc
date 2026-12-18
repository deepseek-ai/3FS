#include "fuse/virt/VirtNode.h"

#include <fmt/format.h>
#include <poll.h>

#include "common/utils/StatusCode.h"

namespace hf3fs::fuse {

VirtAttrs makeVirtDir(meta::InodeId id, uint32_t perm) {
  VirtAttrs attrs;
  attrs.id = id;
  attrs.mode = S_IFDIR | perm;
  return attrs;
}

VirtAttrs makeVirtSymlink(meta::InodeId id, std::string target, uint32_t perm, uint32_t uid, uint32_t gid) {
  VirtAttrs attrs;
  attrs.id = id;
  attrs.mode = S_IFLNK | perm;
  attrs.uid = uid;
  attrs.gid = gid;
  attrs.target = std::move(target);
  return attrs;
}

CoTryTask<VirtAttrs> VirtNode::lookup(meta::InodeId, const std::string &name, const meta::UserInfo &) {
  co_return makeError(MetaCode::kNotFound, "virtual node has no entry '" + name + "'");
}

CoTryTask<VirtAttrs> VirtNode::getattr(meta::InodeId ino, const meta::UserInfo &) {
  co_return makeError(MetaCode::kNotFound, fmt::format("virtual node serves no inode {}", ino));
}

CoTryTask<VirtAttrBatch> VirtNode::getChildrenAttrs(std::span<const meta::InodeId> inos,
                                                    const meta::UserInfo &ui,
                                                    bool) {
  VirtAttrBatch batch(inos.size());
  for (size_t i = 0; i < inos.size(); ++i) {
    auto attrs = co_await getattr(inos[i], ui);
    if (attrs.hasError() && attrs.error().code() == MetaCode::kNotFound) {
      continue;
    }
    CO_RETURN_ON_ERROR(attrs);
    batch.attrs[i] = std::move(*attrs);
  }
  co_return std::move(batch);
}

CoTryTask<VirtEntries> VirtNode::list(meta::InodeId, const meta::UserInfo &) {
  co_return std::make_shared<std::vector<VirtEntry>>();
}

CoTryTask<VirtAttrs> VirtNode::symlink(meta::InodeId,
                                       const std::string &,
                                       const std::string &,
                                       const meta::UserInfo &,
                                       const VirtCaller &) {
  co_return makeError(MetaCode::kNoPermission, "symlink not supported by this virtual node");
}

CoTryTask<void> VirtNode::unlink(meta::InodeId, const std::string &, const meta::UserInfo &) {
  co_return makeError(MetaCode::kNoPermission, "unlink not supported by this virtual node");
}

CoTryTask<void> VirtNode::renameInto(meta::InodeId, const std::string &, const std::string &, const meta::UserInfo &) {
  co_return makeError(MetaCode::kNoPermission, "rename into this virtual node not supported");
}

CoTryTask<VirtAttrs> VirtNode::setattr(meta::InodeId, const struct stat &, int, const meta::UserInfo &) {
  co_return makeError(MetaCode::kNoPermission, "setattr not supported by this virtual node");
}

CoTryTask<std::unique_ptr<VirtFileHandle>> VirtNode::open(meta::InodeId, int, const meta::UserInfo &) {
  co_return makeError(MetaCode::kNoPermission, "open not supported by this virtual node");
}

CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> VirtNode::create(meta::InodeId,
                                                                                  const std::string &,
                                                                                  mode_t,
                                                                                  int,
                                                                                  const meta::UserInfo &) {
  co_return makeError(MetaCode::kNoPermission, "create not supported by this virtual node");
}

CoTryTask<uint64_t> VirtNode::read(VirtFileHandle &, uint64_t, uint8_t *, uint64_t, storage::client::IOBuffer *) {
  co_return makeError(MetaCode::kNoPermission, "read not supported by this virtual node");
}

CoTryTask<uint64_t> VirtNode::write(VirtFileHandle &,
                                    uint64_t,
                                    const uint8_t *,
                                    uint64_t,
                                    storage::client::IOBuffer *,
                                    uint64_t) {
  co_return makeError(MetaCode::kNoPermission, "write not supported by this virtual node");
}

CoTryTask<void> VirtNode::sync(VirtFileHandle &, bool, uint64_t) {
  co_return makeError(MetaCode::kNoPermission, "sync not supported by this virtual node");
}

CoTryTask<void> VirtNode::ioctl(VirtFileHandle &, unsigned int, std::span<const char>) {
  co_return makeError(StatusCode::kNotSupported, "ioctl not supported by this virtual node");
}

CoTryTask<unsigned> VirtNode::poll(VirtFileHandle &, std::function<int()>) {
  co_return POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM;
}

CoTask<void> VirtNode::release(meta::InodeId, VirtFileHandle &) { co_return; }

CoTask<void> VirtNode::forget(meta::InodeId, uint64_t) { co_return; }

CoTask<void> VirtNode::opendir(DirHandle &) { co_return; }

CoTask<void> VirtNode::releasedir(DirHandle &) { co_return; }

}  // namespace hf3fs::fuse
