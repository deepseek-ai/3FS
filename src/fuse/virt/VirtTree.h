#pragma once

#include <memory>
#include <string>

#include "fuse/virt/StaticVirtDir.h"

namespace hf3fs::fuse {

// the name of /3fs-virt; the fuse handlers inject it into the fs root
// listing and lookups
extern const std::string virtDir;
// the meta-shaped inode of /3fs-virt, kept ONLY for injecting the entry into
// the fs root listing (ensureReaddirState seeds it at index 0), where it must
// ride the meta-shaped
// readdir pipeline of the real parent dir. everything else - getattr,
// lookup replies - answers from the virt tree's own VirtAttrs.
extern const meta::Inode virtDirInode;

// the virtual inode tree, mounted as /3fs-virt under the fs root.
// adding a new virtual node = implement VirtNode in its own file next to
// this one (answering getattr for every id it serves, including its own
// dir) + one addChild line in virtTree() (the dentry: name + the id of the
// node's own tag, see the layout in fbs/meta/Common.h) + its tag case in
// virtNodeOf. child order is the listing order of /3fs-virt.
struct VirtTree {
  StaticVirtDir root{makeVirtDir(meta::InodeId::virt(), 0555)};
  VirtNode *rmRf;
  VirtNode *iovs;
  VirtNode *getConf;
  VirtNode *setConf;
  VirtNode *version;
  VirtNode *metaJson;
  // the blob nodes are not mounted under /3fs-virt: blob dirs are real dirs
  // anywhere in the tree (content dispatch), their entries tag kBlob
  std::unique_ptr<VirtNode> blobDir;
  std::unique_ptr<VirtNode> blobFile;
  std::unique_ptr<VirtNode> blobAtomicPut;
  std::unique_ptr<VirtNode> blobDelete;
  std::unique_ptr<VirtNode> blobUsrbio;  // BlobUsrbioNode, the `.hf3fs_usrbio` control files
};

VirtTree &virtTree();

// route a virtual inode id to the node serving it - a pure switch on the
// id's tag (see the layout in fbs/meta/Common.h). null for virtual ids no
// node serves. callers must check ino.isVirt() first.
VirtNode *virtNodeOf(meta::InodeId ino);

// second-layer content dispatch: the
// node, if any, claiming this *real* meta inode by its content - a pure
// function of the inode snapshot, no state, no IO. The claiming node serves
// the directory's content operations (lookup/list/create/unlink)
// addressed by the real id; the inode's identity operations (getattr/setattr/
// rename/statfs) stay on the normal meta path. null = unclaimed.
VirtNode *virtNodeOfInode(const meta::Inode &inode);
}  // namespace hf3fs::fuse
