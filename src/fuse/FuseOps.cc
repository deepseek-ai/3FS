#include "FuseOps.h"

#include <algorithm>
#include <asm-generic/errno-base.h>
#include <asm-generic/errno.h>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <folly/Conv.h>
#include <folly/Range.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/Utility.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <iostream>
#include <linux/fs.h>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

#include "FuseOpenFlags.h"
#include "FuseRequestObservation.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/OptionalUtils.h"
#include "common/utils/Path.h"
#include "common/utils/RequestInfo.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "common/utils/VersionInfo.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "fmt/core.h"
#include "fmt/format.h"
#include "fuse/FuseNotify.h"
#include "fuse/FusePoll.h"
#include "fuse/IoRing.h"
#include "fuse_lowlevel.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc99-extensions"
#pragma clang diagnostic ignored "-Wflexible-array-extensions"
#include "fuse_kernel.h"
#pragma clang diagnostic pop
#include "lib/api/fuse.h"
#include "lib/api/hf3fs.h"

namespace hf3fs::fuse {
namespace {

inline std::string copyStr(const char *str) { return str ? std::string(str) : std::string(); }

inline std::optional<struct fuse_file_info> copyFileInfo(struct fuse_file_info *fi) {
  if (!fi) return std::nullopt;
  return *fi;
}

inline std::vector<char> createBuf(const char *data, size_t size) { return std::vector<char>(data, data + size); }

#ifdef FUSE_READ_ONLY
bool isReadOnlyIoctl(unsigned int cmd) {
  // Keep the read-only build fail-closed: a newly added ioctl stays blocked
  // unless it is explicitly classified here as observation/control-plane safe.
  if (hf3fs::lib::fuse::isHf3fsIocMetaJson(cmd)) return true;
  switch (cmd) {
    case FS_IOC_GETFLAGS:
    case FS_IOC_FSGETXATTR:
    case hf3fs::lib::fuse::HF3FS_IOC_GET_MOUNT_NAME:
    case hf3fs::lib::fuse::HF3FS_IOC_GET_PATH_OFFSET:
    case hf3fs::lib::fuse::HF3FS_IOC_GET_MAGIC_NUM:
    case hf3fs::lib::fuse::HF3FS_IOC_GET_IOCTL_VERSION:
    case hf3fs::lib::fuse::HF3FS_IOC_IOR_POLL:
      return true;
    default:
      return false;
  }
}
#endif

void recordLatency(std::string_view op, uid_t uid, SteadyTime start) {
  auto &d = AsyncFuse::getFuseClientsInstance();
  static const auto mountName = d.fuseRemountPref.value_or(d.fuseMountpoint).native();
  static monitor::LatencyRecorder opLatency("fuse.op.latency",
                                            monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  opLatency.addSample(SteadyClock::now() - start,
                      monitor::TagSet{{monitor::TagKey::kInstance, std::string(op)},
                                      {monitor::TagKey::kUid, folly::to<std::string>(uid)}});
}

CoTask<void> timed(std::string_view op, uid_t uid, SteadyTime start, CoTask<void> task) {
  SCOPE_EXIT { recordLatency(op, uid, start); };
  co_await std::move(task);
}

void hf3fs_init(void *userdata, struct fuse_conn_info *conn) { AsyncFuse::getInstance().handleInit(userdata, conn); }

void hf3fs_destroy(void *userdata) { AsyncFuse::getInstance().handleDestroy(userdata); }

void hf3fs_lookup(fuse_req_t req, fuse_ino_t fparent, const char *name) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  std::optional<MetadataRequestObserver::Ticket> ticket;
  if (auto &observer = AsyncFuse::getFuseClientsInstance().metadataRequestObserver; observer) {
    ticket.emplace(observeLookup(*observer, req, fparent, name, start));
  }
  auto task = fs.handleLookup(req, fparent, copyStr(name), std::move(ticket));
  fs.enqueue(timed("lookup", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_forget(fuse_req_t req, fuse_ino_t fino, uint64_t nlookup) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleForget(req, fino, nlookup);
  fs.enqueue(timed("forget", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_getattr(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  std::optional<MetadataRequestObserver::Ticket> ticket;
  if (auto &observer = AsyncFuse::getFuseClientsInstance().metadataRequestObserver; observer) {
    ticket.emplace(observeGetattr(*observer, req, fino, start));
  }
  auto task = fs.handleGetattr(req, fino, copyFileInfo(fi), std::move(ticket));
  fs.enqueue(timed("getattr", getRequestContext(req).uid, start, std::move(task)));
}

#ifndef FUSE_READ_ONLY
void hf3fs_setattr(fuse_req_t req, fuse_ino_t fino, struct stat *attr, int to_set, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleSetattr(req, fino, *attr, to_set, copyFileInfo(fi));
  fs.enqueue(timed("setattr", getRequestContext(req).uid, start, std::move(task)));
}
#endif

void hf3fs_readlink(fuse_req_t req, fuse_ino_t fino) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleReadlink(req, fino);
  fs.enqueue(timed("readlink", getRequestContext(req).uid, start, std::move(task)));
}

#ifndef FUSE_READ_ONLY
void hf3fs_mknod(fuse_req_t req, fuse_ino_t fparent, const char *name, mode_t mode, dev_t rdev) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleMknod(req, fparent, copyStr(name), mode, rdev);
  fs.enqueue(timed("mknod", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_mkdir(fuse_req_t req, fuse_ino_t fparent, const char *name, mode_t mode) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleMkdir(req, fparent, copyStr(name), mode);
  fs.enqueue(timed("mkdir", getRequestContext(req).uid, start, std::move(task)));
}
#endif

// unlink is always registered: in read-only mode it is needed for removing
// IOV/IoRing entries under the "iovs" virtual directory.
// handleUnlink itself blocks non-iovs operations when FUSE_READ_ONLY.
void hf3fs_unlink(fuse_req_t req, fuse_ino_t fparent, const char *name) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleUnlink(req, fparent, copyStr(name));
  fs.enqueue(timed("unlink", getRequestContext(req).uid, start, std::move(task)));
}

#ifndef FUSE_READ_ONLY
void hf3fs_rmdir(fuse_req_t req, fuse_ino_t fparent, const char *name) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleRmdir(req, fparent, copyStr(name));
  fs.enqueue(timed("rmdir", getRequestContext(req).uid, start, std::move(task)));
}
#endif

// symlink is always registered: in read-only mode it is needed for virtual
// directory operations (IoRing creation via "iovs" and config via "set-conf").
// handleSymlink itself blocks non-virtual-dir operations when FUSE_READ_ONLY.
void hf3fs_symlink(fuse_req_t req, const char *link, fuse_ino_t fparent, const char *name) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleSymlink(req, copyStr(link), fparent, copyStr(name));
  fs.enqueue(timed("symlink", getRequestContext(req).uid, start, std::move(task)));
}

#ifndef FUSE_READ_ONLY
void hf3fs_rename(fuse_req_t req,
                  fuse_ino_t fparent,
                  const char *name,
                  fuse_ino_t fnewparent,
                  const char *newname,
                  unsigned int flags) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleRename(req, fparent, copyStr(name), fnewparent, copyStr(newname), flags);
  fs.enqueue(timed("rename", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_link(fuse_req_t req, fuse_ino_t fino, fuse_ino_t fnewparent, const char *newname) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleLink(req, fino, fnewparent, copyStr(newname));
  fs.enqueue(timed("link", getRequestContext(req).uid, start, std::move(task)));
}
#endif

void hf3fs_open(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info *fi) {
#ifdef FUSE_READ_ONLY
  if (meta::InodeId(fino) != meta::InodeId::metaJson() && fi &&
      (fi->flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND))) {
    fuse_reply_err(req, EROFS);
    return;
  }
#endif
  if (fi) {
    fi->noflush = shouldDisableFlushOnClose(fi->flags);
  }
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  const auto uid = getRequestContext(req).uid;
  if (fi && fs.tryHandleOpen(req, fino, *fi)) {
    recordLatency("open", uid, start);
    return;
  }
  auto task = fs.handleOpen(req, fino, copyFileInfo(fi));
  fs.enqueue(timed("open", uid, start, std::move(task)));
}

void hf3fs_poll(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info *fi, struct fuse_pollhandle *ph) {
  auto start = SteadyClock::now();
  const auto uid = getRequestContext(req).uid;
  if (replyDefaultPoll(req, real_ino(ino))) {
    if (ph) fuse_pollhandle_destroy(ph);
    recordLatency("poll", uid, start);
    return;
  }
  auto &fs = AsyncFuse::getInstance();
  auto handle = std::shared_ptr<fuse_pollhandle>(ph, fuse_pollhandle_destroy);
  fs.enqueue(timed("poll", uid, start, fs.handlePoll(req, ino, copyFileInfo(fi), std::move(handle))));
}

void hf3fs_read(fuse_req_t req, fuse_ino_t fino, size_t size, off_t off, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleRead(req, fino, size, off, copyFileInfo(fi));
  fs.enqueue(timed("read", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_write(fuse_req_t req, fuse_ino_t fino, const char *buf, size_t size, off_t off, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
#ifdef FUSE_READ_ONLY
  if (meta::InodeId(fino) != meta::InodeId::metaJson()) {
    fuse_reply_err(req, EROFS);
    return;
  }
#endif
  // libfuse reuses buf once this returns. A large payload may wait here for a registered buffer
  // (io_bufs.write_pool_wait_when_full), but only while fewer than half of the libfuse threads are waiting.
  auto &clients = AsyncFuse::getFuseClientsInstance();
  const auto &bufs = clients.config->io_bufs();
  auto payload = WritePayload::copy(*clients.writeBufPool,
                                    bufs.write_pool_threshold().toInt(),
                                    buf,
                                    size,
                                    bufs.write_pool_wait_when_full(),
                                    clients.writePoolWaitLimit.get());
  if (payload.hasError()) {
    const bool oversized = payload.error().code() == StatusCode::kInvalidArg;
    XLOGF(CRITICAL, "Failed to copy a write payload: {}", payload.error());
    fuse_reply_err(req, oversized ? EINVAL : ENOMEM);
    return;
  }
  auto task = fs.handleWrite(req, fino, std::move(*payload), off, copyFileInfo(fi));
  fs.enqueue(timed("write", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_flush(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  const auto uid = getRequestContext(req).uid;
  if (fi && fs.tryHandleFlush(req, fino, *fi)) {
    recordLatency("flush", uid, start);
    return;
  }
  auto task = fs.handleFlush(req, fino, copyFileInfo(fi));
  fs.enqueue(timed("flush", uid, start, std::move(task)));
}

void hf3fs_release(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  const auto uid = getRequestContext(req).uid;
  if (fi && fs.tryHandleRelease(req, fino, *fi)) {
    recordLatency("release", uid, start);
    return;
  }
  auto task = fs.handleRelease(req, fino, copyFileInfo(fi));
  fs.enqueue(timed("release", uid, start, std::move(task)));
}

void hf3fs_fsync(fuse_req_t req, fuse_ino_t fino, int datasync, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleFsync(req, fino, datasync, copyFileInfo(fi));
  fs.enqueue(timed(datasync ? "fdatasync" : "fsync", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_opendir(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleOpendir(req, fino, copyFileInfo(fi));
  fs.enqueue(timed("opendir", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_releasedir(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleReleasedir(req, fino, copyFileInfo(fi));
  fs.enqueue(timed("releasedir", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_statfs(fuse_req_t req, fuse_ino_t fino) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleStatfs(req, fino);
  fs.enqueue(timed("statfs", getRequestContext(req).uid, start, std::move(task)));
}

#ifndef FUSE_READ_ONLY
void hf3fs_setxattr(fuse_req_t req, fuse_ino_t fino, const char *cname, const char *cvalue, size_t size, int flags) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleSetxattr(req, fino, copyStr(cname), createBuf(cvalue, size), flags);
  fs.enqueue(timed("setxattr", getRequestContext(req).uid, start, std::move(task)));
}
#endif

void hf3fs_getxattr(fuse_req_t req, fuse_ino_t fino, const char *cname, size_t size) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleGetxattr(req, fino, copyStr(cname), size);
  fs.enqueue(timed("getxattr", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_listxattr(fuse_req_t req, fuse_ino_t fino, size_t size) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleListxattr(req, fino, size);
  fs.enqueue(timed("listxattr", getRequestContext(req).uid, start, std::move(task)));
}

#ifndef FUSE_READ_ONLY
void hf3fs_removexattr(fuse_req_t req, fuse_ino_t fino, const char *cname) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleRemovexattr(req, fino, copyStr(cname));
  fs.enqueue(timed("removexattr", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_create(fuse_req_t req, fuse_ino_t fparent, const char *name, mode_t mode, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleCreate(req, fparent, copyStr(name), mode, copyFileInfo(fi));
  fs.enqueue(timed("create", getRequestContext(req).uid, start, std::move(task)));
}
#endif

void hf3fs_ioctl(fuse_req_t req,
                 fuse_ino_t fino,
                 unsigned int cmd,
                 void *arg,
                 struct fuse_file_info *fi,
                 unsigned flags,
                 const void *in_buf,
                 size_t in_bufsz,
                 size_t out_bufsz) {
#ifdef FUSE_READ_ONLY
  if (!isReadOnlyIoctl(cmd)) {
    fuse_reply_err(req, EROFS);
    return;
  }
#endif
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleIoctl(req,
                             fino,
                             cmd,
                             arg,
                             copyFileInfo(fi),
                             flags,
                             createBuf((const char *)in_buf, in_bufsz),
                             out_bufsz);
  fs.enqueue(timed("ioctl", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_readdir(fuse_req_t req, fuse_ino_t fino, size_t size, off_t off, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleReaddir(req, fino, size, off, copyFileInfo(fi));
  fs.enqueue(timed("readdir", getRequestContext(req).uid, start, std::move(task)));
}

void hf3fs_readdirplus(fuse_req_t req, fuse_ino_t fino, size_t size, off_t off, struct fuse_file_info *fi) {
  auto start = SteadyClock::now();
  auto &fs = AsyncFuse::getInstance();
  auto task = fs.handleReaddirplus(req, fino, size, off, copyFileInfo(fi));
  fs.enqueue(timed("readdirplus", getRequestContext(req).uid, start, std::move(task)));
}

}  // namespace

const fuse_lowlevel_ops &getFuseOps() {
  static struct fuse_lowlevel_ops ops = {};
  if (ops.init == nullptr) {
    ops.init = hf3fs_init;
    ops.destroy = hf3fs_destroy;
    ops.lookup = hf3fs_lookup;
    ops.forget = hf3fs_forget;
    ops.getattr = hf3fs_getattr;
    ops.readlink = hf3fs_readlink;
    ops.open = hf3fs_open;
    ops.poll = hf3fs_poll;
    ops.read = hf3fs_read;
    // Read-only builds accept writes only to the JSON command transport.
    ops.write = hf3fs_write;
    ops.flush = hf3fs_flush;
    ops.release = hf3fs_release;
    ops.fsync = hf3fs_fsync;
    ops.opendir = hf3fs_opendir;
    ops.releasedir = hf3fs_releasedir;
    ops.statfs = hf3fs_statfs;
    ops.getxattr = hf3fs_getxattr;
    ops.listxattr = hf3fs_listxattr;
    ops.ioctl = hf3fs_ioctl;
    ops.readdir = hf3fs_readdir;
    ops.readdirplus = hf3fs_readdirplus;
    // symlink and unlink are always registered: needed for virtual directory
    // operations (IoRing creation/removal via "iovs", config via "set-conf")
    // even in read-only builds.
    ops.symlink = hf3fs_symlink;
    ops.unlink = hf3fs_unlink;
#ifndef FUSE_READ_ONLY
    // Mutation operations: only registered in read-write builds.
    // When FUSE_READ_ONLY is defined, these remain nullptr and the kernel
    // FUSE layer returns ENOSYS without entering userspace.
    ops.setattr = hf3fs_setattr;
    ops.mknod = hf3fs_mknod;
    ops.mkdir = hf3fs_mkdir;
    ops.rmdir = hf3fs_rmdir;
    ops.rename = hf3fs_rename;
    ops.link = hf3fs_link;
    ops.setxattr = hf3fs_setxattr;
    ops.removexattr = hf3fs_removexattr;
    ops.create = hf3fs_create;
#endif
  }
  return ops;
}

}  // namespace hf3fs::fuse
