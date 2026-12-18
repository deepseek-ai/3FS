#include "fuse/virt/BlobDeleteNode.h"

#include <fcntl.h>
#include <folly/ScopeGuard.h>

#include "common/utils/StatusCode.h"
#include "fuse/AsyncFuse.h"
#include "fuse/FuseNotify.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();

bool isSession(meta::InodeId ino) { return ino.virtPayload() & meta::InodeId::kBlobDeleteEntryBit; }
}  // namespace

CoTryTask<VirtAttrs> BlobDeleteNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  if (!isSession(ino)) {
    co_return co_await BlobPortalDirNode::getattr(ino, ui);
  }
  auto entry = entries_.get(ino);
  if (!entry) {
    co_return makeError(MetaCode::kNotFound, "delete session forgotten");
  }
  co_return entry->attrs();
}

CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>>
BlobDeleteNode::createSession(const meta::Inode &dir, const std::string &name, int flags, const meta::UserInfo &ui) {
#ifdef FUSE_READ_ONLY
  co_return makeError(StatusCode::kReadOnlyMode, "read-only fuse build");
#else
  if (d.userConfig.readonly(ui)) {
    co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
  }
  if (!d.blobDirActive()) {
    co_return makeError(MetaCode::kNotFound, "blob directory support is disabled");
  }
  if ((flags & O_ACCMODE) != O_WRONLY || (flags & (O_TRUNC | O_APPEND))) {
    co_return makeError(MetaCode::kNoPermission, "blob delete requires write-only create without truncate or append");
  }
  if (blobdir::BlobDirectory::validateName(name).hasError()) {
    co_return name.size() > blobdir::BlobDirectory::kMaxNameLength
        ? makeError(MetaCode::kNameTooLong, "blob name too long")
        : makeError(MetaCode::kNoPermission, "invalid blob name");
  }
  CO_RETURN_ON_ERROR(d.checkBlobAcl(dir.acl, ui, meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC)));
  // The common directory path has already checked liveness. CREATE holds the
  // parent i_rwsem: allocate local state only, without touching the blob index.
  auto handle = std::make_unique<BlobDeleteFileHandle>();
  handle->ui = ui;
  handle->entry = entries_.bind(dir, name);
  auto rollback = folly::makeGuard([&] { entries_.release(handle->entry->vino, 2); });
  auto attrs = handle->entry->attrs();
  rollback.dismiss();
  co_return std::make_pair(std::move(attrs), std::move(handle));
#endif
}

CoTryTask<void> BlobDeleteNode::commit(BlobDeleteFileHandle &fh) {
#ifdef FUSE_READ_ONLY
  co_return makeError(StatusCode::kReadOnlyMode, "read-only fuse build");
#else
  if (d.userConfig.readonly(fh.ui)) {
    co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
  }
  // Like put, authority is acquired at CREATE. Commit rechecks liveness, not
  // the open-time ACL. The session snapshot does not pin the portal table.
  const auto &entry = fh.entry;
  const auto &dir = entry->dir;
  CO_RETURN_ON_ERROR(co_await d.ensureBlobDirAlive(dir.id, fh.ui));
  const auto before = d.blobTable.observation();
  auto removed = co_await d.blobDir->removeBlob(fh.ui, dir.id, dir.asDirectory().layout, entry->name);
  CO_RETURN_ON_ERROR(removed);
  if (*removed) {
    d.blobTable.unbindName(dir.id, entry->name, **removed, before);
  } else {
    d.blobTable.observe(dir.id, entry->name, {}, before);
  }
  // Update existence for the deletion, but expire the real name even when
  // absent. Wait outside the table lock before completing the one-shot commit.
  folly::coro::Baton notified;
  d.notifier.add([entry, &notified] {
    notify_inval_entry(entry->dir.id, entry->name);
    notified.post();
  });
  co_await notified;
  co_return Void{};
#endif
}

CoTryTask<void> BlobDeleteNode::sync(VirtFileHandle &fh, bool isFsync, uint64_t) {
  auto &handle = static_cast<BlobDeleteFileHandle &>(fh);
  if (!isFsync) {
    co_return Void{};
  }
  auto lock = co_await handle.mtx.co_scoped_lock();
  if (!handle.result) {
    if (d.userConfig.readonly(handle.ui)) {
      co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
    }
    handle.result = co_await commit(handle);
  }
  co_return *handle.result;
}

CoTask<void> BlobDeleteNode::release(meta::InodeId ino, VirtFileHandle &) {
  entries_.release(ino, 1);
  co_return;
}

CoTask<void> BlobDeleteNode::forget(meta::InodeId ino, uint64_t n) {
  if (isSession(ino)) {
    entries_.release(ino, n);
  } else {
    co_await BlobPortalDirNode::forget(ino, n);
  }
}
}  // namespace hf3fs::fuse
