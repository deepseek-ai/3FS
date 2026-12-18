#pragma once

#include <string>

#include "fbs/meta/Common.h"

// libfuse requires the API version to be picked before its headers are read;
// keep the value in lockstep with FuseClients.h (redefining to the same value
// is fine when both are included)
#define FUSE_USE_VERSION 312
#include "fuse_lowlevel.h"

namespace hf3fs::fuse {
// kernel inode number <-> InodeId. the kernel fixes the root nodeid
// (FUSE_ROOT_ID), so the tree roots swap places with their raw values
meta::InodeId real_ino(fuse_ino_t ino);
fuse_ino_t linux_ino(meta::InodeId ino);

// ask the kernel to drop a cached inode / dentry. shared by the fuse
// handlers and the virtual nodes (the one fuse-adjacent thing a node may do)
void notify_inval_inode(meta::InodeId inodeId);
void notify_inval_entry(meta::InodeId parent, std::string name);
}  // namespace hf3fs::fuse
