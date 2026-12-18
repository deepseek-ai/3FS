#include "fuse/virt/BlobDirNode.h"

#include <fcntl.h>
#include <folly/logging/xlog.h>

#include "common/utils/StatusCode.h"
#include "fuse/AsyncFuse.h"
#include "fuse/BlobDir.h"
#include "fuse/virt/BlobDeleteNode.h"
#include "fuse/virt/BlobPutDirNode.h"
#include "fuse/virt/BlobUsrbioNode.h"
#include "fuse/virt/VirtTree.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();
}  // namespace

// the directory's materialized snapshot - the addressing input (dirId + the
// immutable layout) and the permission input (the real Acl, same source the
// meta service judges by). Content dispatch just proved the inode is a
// materialized blob dir, so a miss here is the narrow forget race or
// an internal bug; both answer kNotFound and the kernel re-lookups.
CoTryTask<meta::Inode> blobDirInode(meta::InodeId dirId, bool routed, std::shared_ptr<RcInode> *rcinode) {
  std::shared_ptr<RcInode> pi;
  {
    auto lock = co_await d.inodesMutex.co_scoped_lock_shared();
    auto it = d.inodes.find(dirId);
    if (it != d.inodes.end()) {
      pi = it->second;
    }
  }
  if (!pi) {
    co_return makeError(MetaCode::kNotFound, "blob dir not materialized");
  }
  auto snapshot = pi->inode.load()->inode;
  if (!snapshot.isBlobDir()) {
    XLOGF_IF(DFATAL, routed, "inode {} routed to the blob dir node but is not a blob dir", dirId);
    co_return makeError(MetaCode::kNotFound, "not a blob dir");
  }
  // a newer directory format fails every content operation (EOPNOTSUPP) instead of being
  // addressed under the wrong rules
  if (auto format = blobdir::BlobDirectory::checkDirFormat(snapshot); format.hasError()) {
    XLOGF_EVERY_MS(WARN, 60000, "{}", format.error());
    CO_RETURN_ERROR(format);
  }
  if (rcinode) {
    *rcinode = std::move(pi);
  }
  co_return snapshot;
}

namespace {
// a committed entry's reply attrs: synthesis from the generation state plus
// the blob_dir timeout overrides (nullopt falls back to the global config)
VirtAttrs committedEntryAttrs(const BlobInode &inode, const BlobAttrs &cached) {
  auto attrs = blobEntryAttrs(inode, *cached.attr);
  attrs.entryTimeout = d.config->blob_dir().entry_timeout();
  attrs.attrTimeout = cached.needsRefresh ? std::optional<double>(0) : d.config->blob_dir().attr_timeout();
  return attrs;
}
}  // namespace

CoTryTask<VirtAttrs> BlobDirNode::lookup(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) {
  if (name == BlobPutDirNode::kName || name == BlobDeleteNode::kName || name == BlobUsrbioNode::kName) {
    auto dir = co_await blobDirInode(parent);
    CO_RETURN_ON_ERROR(dir);
    CO_RETURN_ON_ERROR(d.checkBlobAcl(dir->acl, ui, meta::AccessType::EXEC));
    if (name == BlobUsrbioNode::kName) {
      co_return BlobUsrbioNode::attrs(*dir);
    }
    if (name == BlobDeleteNode::kName) {
      co_return static_cast<BlobDeleteNode *>(virtTree().blobDelete.get())->bind(*dir);
    }
    co_return static_cast<BlobPutDirNode *>(virtTree().blobAtomicPut.get())->bind(*dir);
  }
  if (blobdir::BlobDirectory::validateName(name).hasError()) {
    // never-valid names cannot exist
    co_return makeError(MetaCode::kNotFound, "not a valid blob name");
  }
  auto dirInode = co_await blobDirInode(parent);
  CO_RETURN_ON_ERROR(dirInode);
  // the last hop of the path walk, aligned with meta's PathResolve
  CO_RETURN_ON_ERROR(d.checkBlobAcl(dirInode->acl, ui, meta::AccessType::EXEC));

  const auto &layout = dirInode->asDirectory().layout;
  const auto before = d.blobTable.observation();
  auto attr = co_await d.blobDir->statBlob(ui, dirInode->id, layout, name);
  CO_RETURN_ON_ERROR(attr);
  if (!attr->has_value()) {
    d.blobTable.observe(dirInode->id, name, {}, before);
    // kNotFound and nothing else: the handler never seeds a negative dentry
    // for blob content, commit-vs-lookup races stay closed
    co_return makeError(MetaCode::kNotFound, "blob not found");
  }
  // the bind carries the entry reply's kernel reference itself
  auto [bound, cached] = d.blobTable.bindObserved(dirInode->id,
                                                  layout,
                                                  name,
                                                  **attr,
                                                  dirInode->acl,
                                                  before,
                                                  blobdir::BlobDirectory::putDataLayout(dirInode->asDirectory()));
  co_return committedEntryAttrs(*bound, cached);
}

CoTryTask<VirtEntries> BlobDirNode::list(meta::InodeId ino, const meta::UserInfo &ui) {
  auto dirInode = co_await blobDirInode(ino);
  CO_RETURN_ON_ERROR(dirInode);
  CO_RETURN_ON_ERROR(d.checkBlobAcl(dirInode->acl, ui, meta::AccessType::READ));

  const auto &layout = dirInode->asDirectory().layout;
  const auto before = d.blobTable.observation();
  auto blobs = co_await d.blobDir->listBlobs(ui, dirInode->id, layout);
  CO_RETURN_ON_ERROR(blobs);

  // the snapshot holds one reference per entry (carried by the bind itself),
  // returned by its deleter when the dir handle lets go - the
  // bindings stay pinned while paged
  auto entries = std::make_unique<std::vector<VirtEntry>>();
  entries->reserve(blobs->size());
  const auto putDataLayout = blobdir::BlobDirectory::putDataLayout(dirInode->asDirectory());
  for (const auto &blob : *blobs) {
    auto [bound, cached] =
        d.blobTable.bindObserved(dirInode->id, layout, blob.name, blob.attr(), dirInode->acl, before, putDataLayout);
    entries->push_back(VirtEntry{blob.name, committedEntryAttrs(*bound, cached)});
  }
  co_return VirtEntries(entries.release(), [](std::vector<VirtEntry> *v) {
    for (const auto &ent : *v) {
      d.blobTable.release(ent.attrs.id, 1);
    }
    delete v;
  });
}

CoTryTask<VirtAttrBatch> BlobDirNode::getChildrenAttrs(std::span<const meta::InodeId> inos,
                                                       const meta::UserInfo &,
                                                       bool retain) {
  auto batch = d.blobTable.getChildrenAttrs(inos, retain);
  const auto attrTimeout = d.config->blob_dir().attr_timeout();
  for (auto &attrs : batch.attrs) {
    if (attrs) {
      if (!attrs->attrTimeout) attrs->attrTimeout = attrTimeout;
    }
  }
  co_return std::move(batch);
}

CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> BlobDirNode::create(meta::InodeId parent,
                                                                                     const std::string &name,
                                                                                     mode_t mode,
                                                                                     int flags,
                                                                                     const meta::UserInfo &ui) {
  // the mode parameter is deliberately ignored: the authorization
  // boundary is the directory Acl, entry modes are synthesized
  (void)mode;
  auto dir = co_await blobDirInode(parent);
  CO_RETURN_ON_ERROR(dir);
  co_return co_await createPut(*dir, name, flags, ui, BlobPutContext::Origin::Create);
}

CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> BlobDirNode::createPut(const meta::Inode &dir,
                                                                                        const std::string &name,
                                                                                        int flags,
                                                                                        const meta::UserInfo &ui,
                                                                                        BlobPutContext::Origin origin) {
#ifdef FUSE_READ_ONLY
  co_return makeError(StatusCode::kReadOnlyMode, "read-only fuse build");
#else
  if (d.userConfig.readonly(ui)) {
    co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
  }
  if (!d.blobDirActive()) {
    co_return makeError(MetaCode::kNotFound, "blob directory support is disabled");
  }
  const auto accmode = flags & O_ACCMODE;
  if ((accmode != O_WRONLY && accmode != O_RDWR) || (flags & O_APPEND)) {
    co_return makeError(MetaCode::kNoPermission, "blob create requires write access, no append");
  }
  if (blobdir::BlobDirectory::validateName(name).hasError()) {
    co_return name.size() > blobdir::BlobDirectory::kMaxNameLength
        ? makeError(MetaCode::kNameTooLong, "blob name too long")
        : makeError(MetaCode::kNoPermission, "invalid blob name");
  }
  // the session semantics are declared in the open flags: O_EXCL is a
  // conditional create (the index's conditional write arbitrates at commit -
  // first committer wins, the loser gets EEXIST at commit); "wb" (O_TRUNC)
  // and non-exclusive atomic puts are unconditional replacements.
  blobdir::BlobDirectory::PutMode putMode;
  if (flags & O_EXCL) {
    putMode = blobdir::BlobDirectory::PutMode::kFailIfExists;
  } else if ((flags & O_TRUNC) || origin == BlobPutContext::Origin::AtomicPut) {
    putMode = blobdir::BlobDirectory::PutMode::kReplace;
  } else {
    co_return makeError(MetaCode::kNoPermission, "blob create must declare O_EXCL or O_TRUNC");
  }

  CO_RETURN_ON_ERROR(d.checkBlobAcl(dir.acl, ui, meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC)));
  // on-demand directory liveness: a put session only starts within a
  // fresh confirmation window - the cached snapshot above proves nothing
  // about deletion, so an expired window re-stats here, front-loading a
  // deleted directory to open() instead of a minutes-later commit failure
  CO_RETURN_ON_ERROR(co_await d.ensureBlobDirAlive(dir.id, ui));

  const auto &layout = dir.asDirectory().layout;
  const bool enableCommitMarker = d.config->blob_dir().enable_commit_marker();
  auto putDataLayout = blobdir::BlobDirectory::putDataLayout(dir.asDirectory());
  auto session =
      co_await d.blobDir->beginPut(ui, dir.id, layout, name, putMode, std::nullopt, enableCommitMarker, putDataLayout);
  CO_RETURN_ON_ERROR(session);
  auto ctx = std::make_unique<BlobPutContext>(std::move(*session), origin, enableCommitMarker);

  // The provisional binding is private to this session and never enters the
  // real name slot before commit. The atomic portal stays ENOENT afterwards
  // too; an existing real target remains readable throughout staging.
  // The bind carries the CREATE reply's kernel reference itself.
  auto bound = d.blobTable.bindProvisional(dir.id, layout, name, ctx->session.putUuid(), dir.acl, putDataLayout);
  d.blobTable.openHandle(bound->vino);
  countBlobSessions(1);

  auto attrs = blobEntryAttrs(*bound, *d.blobTable.attrs(*bound).attr);
  attrs.entryTimeout = 0.0;
  attrs.attrTimeout = 0.0;
  auto handle = std::make_unique<BlobVirtFileHandle>(bound, std::move(ctx), ui);
  co_return std::make_pair(std::move(attrs), std::move(handle));
#endif
}

CoTryTask<void> BlobDirNode::unlink(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) {
  // the unified content dispatch runs before the handler's readonly checks
  // (iovs unlink must stay available on readonly mounts), so blob unlink
  // enforces readonly itself
#ifdef FUSE_READ_ONLY
  (void)parent;
  (void)name;
  (void)ui;
  co_return makeError(StatusCode::kReadOnlyMode, "read-only fuse build");
#else
  if (d.userConfig.readonly(ui)) {
    co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
  }
  if (blobdir::BlobDirectory::validateName(name).hasError()) {
    co_return makeError(MetaCode::kNotFound, "not a valid blob name");
  }
  auto dirInode = co_await blobDirInode(parent);
  CO_RETURN_ON_ERROR(dirInode);
  CO_RETURN_ON_ERROR(
      d.checkBlobAcl(dirInode->acl, ui, meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC)));

  // provisional names are unreachable by path, so this only ever
  // targets committed blobs; no notify_inval_entry either - the kernel drops
  // the dentry itself on a successful unlink reply
  const auto before = d.blobTable.observation();
  auto removed = co_await d.blobDir->removeBlob(ui, dirInode->id, dirInode->asDirectory().layout, name);
  CO_RETURN_ON_ERROR(removed);
  if (!*removed) {
    d.blobTable.observe(dirInode->id, name, {}, before);
    co_return makeError(MetaCode::kNotFound, "blob not found");
  }
  d.blobTable.unbindName(dirInode->id, name, **removed, before);
  co_return Void{};
#endif
}

}  // namespace hf3fs::fuse
