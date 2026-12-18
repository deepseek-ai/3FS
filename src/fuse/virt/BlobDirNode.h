#pragma once

#include "fuse/BlobDir.h"
#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

struct RcInode;

// The materialized snapshot of the blob directory `dirId` from FuseClients::inodes:
// kNotFound when the inode is not cached or not a blob directory, an error for an
// unsupported directory format. `routed`: content dispatch has proved `dirId` a blob
// directory, so anything else is a bug; ids from USRBIO submissions are unproved.
// `rcinode`, when given, receives the cached inode on success.
CoTryTask<meta::Inode> blobDirInode(meta::InodeId dirId,
                                    bool routed = true,
                                    std::shared_ptr<RcInode> *rcinode = nullptr);

// VirtNode serving blob directories' *content* operations
// including lookup/list and create/unlink.
// Reached through the second-layer content dispatch
// (virtNodeOfInode), addressed by the directory's real inode id - the
// addressing inputs (dirId + the immutable layout) come from the
// materialized snapshot in FuseClients::inodes, which content dispatch just
// proved to exist. The directory's identity operations (getattr/setattr/
// rename/statfs) never come here - they stay on the normal meta path.
class BlobDirNode : public VirtNode {
 public:
  CoTryTask<VirtAttrs> lookup(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) override;
  CoTryTask<VirtEntries> list(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtAttrBatch> getChildrenAttrs(std::span<const meta::InodeId> inos,
                                            const meta::UserInfo &ui,
                                            bool retain) override;
  CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> create(meta::InodeId parent,
                                                                          const std::string &name,
                                                                          mode_t mode,
                                                                          int flags,
                                                                          const meta::UserInfo &ui) override;
  CoTryTask<void> unlink(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) override;

  // Shared put setup; the snapshot always addresses a real blob directory.
  static CoTryTask<std::pair<VirtAttrs, std::unique_ptr<VirtFileHandle>>> createPut(const meta::Inode &dir,
                                                                                    const std::string &name,
                                                                                    int flags,
                                                                                    const meta::UserInfo &ui,
                                                                                    BlobPutContext::Origin origin);
};
}  // namespace hf3fs::fuse
