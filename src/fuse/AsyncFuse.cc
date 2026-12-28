#include "AsyncFuse.h"

#include <algorithm>
#include <array>
#include <asm-generic/errno-base.h>
#include <asm-generic/errno.h>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <folly/Range.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/Utility.h>
#include <folly/json.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <iostream>
#include <linux/fs.h>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/types.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "FuseCapabilities.h"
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
#include "fuse/FuseRequestObservation.h"
#include "fuse/FuseTimes.h"
#include "fuse/IoRing.h"
#include "fuse/MetaJsonIoctl.h"
#include "fuse/ProcInfo.h"
#include "fuse/RemovalMetrics.h"
#include "fuse/virt/MetaJsonNode.h"
#include "fuse/virt/RmRfNode.h"
#include "fuse/virt/VirtTree.h"
#include "fuse_lowlevel.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc99-extensions"
#pragma clang diagnostic ignored "-Wflexible-array-extensions"
#include "fuse_kernel.h"
#pragma clang diagnostic pop
#include "lib/api/fuse.h"
#include "lib/api/hf3fs.h"

namespace hf3fs::fuse {
FuseClients &d = AsyncFuse::getFuseClientsInstance();

fuse_ctx getRequestContext(fuse_req_t req) { return d.rootUserMapping.map(*fuse_req_ctx(req)); }

void AsyncFuse::init(const FuseConfig &config) {
  pool_ = std::make_unique<DynamicCoroutinesPool>(config.async_fuse_worker(),
                                                  "async_fuse_worker",
                                                  config.async_fuse_executor_shards(),
                                                  true);
  pool_->start();
}

monitor::CountRecorder fuseOp{"fuse.op"};
void record(std::string_view op, uid_t uid) {
  fuseOp.addSample(
      1,
      {{monitor::TagKey::kInstance, std::string(op)}, {monitor::TagKey::kUid, folly::to<std::string>(uid)}});
}

class RequestInfo : public hf3fs::RequestInfo, folly::NonCopyableNonMovable {
 public:
  RequestInfo(fuse_req_t req)
      : req_(req) {}

  static auto set(fuse_req_t req) {
    return folly::ShallowCopyRequestContextScopeGuard(hf3fs::RequestInfo::token(), std::make_unique<RequestInfo>(req));
  }

  std::string describe() const override { return fmt::format("{}@fuse", fuse_req_ctx(req_)->pid); }
  bool canceled() const override {
    if (!d.config->enable_interrupt()) {
      return false;
    }
    return fuse_req_interrupted(req_);
  }

 private:
  fuse_req_t req_;
};

template <typename Awaitable>
auto withRequestInfo(fuse_req_t req,
                     Awaitable &&awaitable) -> folly::coro::Task<typename folly::coro::semi_await_result_t<Awaitable>> {
  auto guard = RequestInfo::set(req);
  co_return co_await std::forward<Awaitable>(awaitable);
}

namespace {
// File type bits of a directory entry for readdir; 0 (DT_UNKNOWN) when the entry cannot tell.
mode_t entryTypeMode(const DirEntry &ent) {
  if (ent.isFile()) return S_IFREG;
  if (ent.isDirectory()) return S_IFDIR;
  if (ent.isSymlink()) return S_IFLNK;
  if (ent.isSpecial() && ent.specialKind) return *ent.specialKind == meta::Special::Kind::Socket ? S_IFSOCK : S_IFIFO;
  return 0;
}

void fillLinuxStat(struct ::stat &statbuf, const Inode &inode) {
  statbuf.st_dev = statbuf.st_rdev = 0;
  statbuf.st_ino = linux_ino(inode.id);

  statbuf.st_blksize = inode.isFile()        ? inode.asFile().layout.chunkSize.u32()
                       : inode.isDirectory() ? inode.asDirectory().layout.chunkSize.u32()
                                             : 0;

  auto type = inode.isFile()        ? S_IFREG
              : inode.isDirectory() ? S_IFDIR
              : inode.isSymlink()   ? S_IFLNK
              : inode.isSpecial()   ? (inode.asSpecial().kind == meta::Special::Kind::Socket ? S_IFSOCK : S_IFIFO)
                                    : 0;
  XLOGF_IF(FATAL, !type, "Invalid inode type, {}", inode);

  statbuf.st_mode = (inode.acl.perm.toUnderType() & ALLPERMS) | type;
  statbuf.st_nlink = inode.nlink;
  statbuf.st_uid = inode.acl.uid.toUnderType();
  statbuf.st_gid = inode.acl.gid.toUnderType();
  statbuf.st_size = inode.isFile()      ? inode.asFile().length
                    : inode.isSymlink() ? inode.asSymlink().target.native().size()
                                        : 0;
  if (inode.isFile()) {
    statbuf.st_blocks = folly::divCeil(inode.asFile().physicalSize.value_or(statbuf.st_size), 512);
  } else {
    statbuf.st_blocks = 0;
  }
  setTime(statbuf.st_atim, inode.atime);
  setTime(statbuf.st_mtim, inode.mtime);
  setTime(statbuf.st_ctim, inode.ctime);
}

// virtual inodes: report exactly what VirtAttrs states. every remaining stat
// field is an explicit choice rather than a fabricated meta default: nlink is
// a plain 1, blksize stays 0 unless the attrs state a chunkSize - blob
// entries do, everything else keeps the historical 0 (the old fabricated
// meta::Inodes yielded 0 too - their default-constructed layouts had
// chunkSize 0 - and the kernel substitutes its per-sb block size for a 0
// blksize, so userspace sees 4 KiB either way), and times report
// VirtAttrs::mtime when stated, else pin to the 2023-06-01 constant the
// virtual tree has always shown (the serde default of meta timestamps)
void fillLinuxStat(struct ::stat &statbuf, const VirtAttrs &attrs) {
  memset(&statbuf, 0, sizeof(statbuf));
  statbuf.st_ino = linux_ino(attrs.id);
  statbuf.st_mode = attrs.mode;
  statbuf.st_nlink = 1;
  statbuf.st_uid = attrs.uid;
  statbuf.st_gid = attrs.gid;
  statbuf.st_size = attrs.isFile() ? (off_t)attrs.length : (off_t)attrs.target.size();
  if (attrs.isFile()) {
    // same accounting as regular files without physicalSize: the logical
    // length in 512-byte units. storage allocates by written length, not by
    // the layout chunkSize, so chunk rounding would overstate small blobs
    statbuf.st_blksize = attrs.chunkSize;
    statbuf.st_blocks = folly::divCeil(attrs.length, uint64_t(512));
  }
  if (attrs.mtime.toMicroseconds() != 0) {
    setTime(statbuf.st_atim, attrs.mtime);
    setTime(statbuf.st_mtim, attrs.mtime);
    setTime(statbuf.st_ctim, attrs.mtime);
  } else {
    static constexpr time_t kVirtTime = 1685548800;
    statbuf.st_atim.tv_sec = statbuf.st_mtim.tv_sec = statbuf.st_ctim.tv_sec = kVirtTime;
  }
}

void fillVirtEntry(struct fuse_entry_param *e, const VirtAttrs &attrs) {
  fillLinuxStat(e->attr, attrs);
  e->ino = e->attr.st_ino;
  // per-reply timeout overrides (nullopt keeps whatever init_entry chose)
  if (attrs.entryTimeout.has_value()) {
    e->entry_timeout = *attrs.entryTimeout;
  }
  if (attrs.attrTimeout.has_value()) {
    e->attr_timeout = *attrs.attrTimeout;
  }
}

void init_entry(struct fuse_entry_param *e, double attr_timeout, double entry_timeout) {
  memset(e, 0, sizeof(*e));
  e->attr_timeout = attr_timeout;
  e->entry_timeout = entry_timeout;
}

bool isSessionlessName(std::string_view name) { return d.sessionlessSuffixes.rlock()->matches(name); }

// Writable opens of this inode skip the Meta write session.
bool sessionlessWrite(const RcInode &inode) {
  return d.config->sessionless_write().enable() && inode.sessionlessName.load(std::memory_order_relaxed);
}

// An absent tag preserves the last name seen. A nonmatching name clears the tag.
std::optional<bool> sessionlessNameTag(std::string_view name) {
  if (!d.config->sessionless_write().enable()) return std::nullopt;
  return isSessionlessName(name);
}

CoTask<void> add_entry(const Inode &inode,
                       struct fuse_entry_param *e,
                       SteadyTime timestamp,
                       std::optional<bool> nameTag = std::nullopt) {
  if (e) {
    fillLinuxStat(e->attr, inode);
    e->ino = e->attr.st_ino;
  }

  // the only virtual inode that still reaches here is /3fs-virt riding the
  // fs root listing (seeded into every root ReaddirState, see
  // ensureReaddirState). virtual inodes are never materialized: their serving
  // node owns all their state, and their forgets route to VirtNode::forget
  if (inode.id.isVirt()) {
    co_return;
  }

  // Adding a cached inode's lookup reference only needs the shared lock: references are removed,
  // and entries erased, only under the exclusive one. A miss rechecks under the exclusive lock,
  // which an insert keeps.
  auto shared = co_await d.inodesMutex.co_scoped_lock_shared();
  std::unique_lock<folly::coro::SharedMutexFair> lock;
  auto it = d.inodes.find(inode.id);
  if (it == d.inodes.end()) {
    shared.unlock();
    lock = co_await d.inodesMutex.co_scoped_lock();
    it = d.inodes.find(inode.id);
  }
  if (it != d.inodes.end()) {
    auto rcinode = it->second;
    // Reserve this reply's lookup reference before releasing the table lock.
    // Per-inode attribute updates must not block unrelated cached inodes.
    rcinode->refcount++;
    if (lock) {
      lock.unlock();
    } else {
      shared.unlock();
    }
    if (nameTag) rcinode->sessionlessName.store(*nameTag, std::memory_order_relaxed);
    if (e && inode.isFile()) {
      auto shown = inode;
      co_await rcinode->updateForReply(shown, d.config->time_granularity());
      fillLinuxStat(e->attr, shown);
    } else {
      co_await rcinode->update(inode);
    }
    if (inode.isFile() || inode.isDirectory() || inode.isSpecial()) {
      rcinode->storeInodeSnapshot(inode, timestamp);
    }
  } else {
    auto ptr = std::make_shared<RcInode>(inode, 1, timestamp);
    if (nameTag) ptr->sessionlessName.store(*nameTag, std::memory_order_relaxed);
    co_await ptr->updateDynamicAttr();
    d.inodes.insert({inode.id, ptr});
  }
  d.updateBlobDirAcl(inode, timestamp);
}

CoTask<void> add_named_entry(const Inode &inode,
                             struct fuse_entry_param *e,
                             SteadyTime timestamp,
                             std::string_view name) {
  return add_entry(inode, e, timestamp, inode.isFile() ? sessionlessNameTag(name) : std::nullopt);
}

CoTask<void> remove_entry(InodeId ino, int n) {
  auto lock = co_await d.inodesMutex.co_scoped_lock();
  auto it = d.inodes.find(ino);
  if (it == d.inodes.end()) {
    XLOGF(ERR, "remove_entry(ino={}): inode not found in list.", ino);
  } else {
    auto &rcinode = it->second;
    if (rcinode->refcount >= n) {
      rcinode->refcount -= n;
      if (rcinode->refcount == 0 && !(co_await d.pendingCommits.coLock())->contains(ino)) {
        d.inodes.erase(it);
      }
    } else {
      XLOGF(ERR, "remove_entry(ino={}): inode refcount less than {}.", ino, n);
    }
  }
}

template <typename T>
void handle_error(fuse_req_t req,
                  const hf3fs::Result<T> &ret,
                  bool entry = false,
                  MetadataRequestObserver::Ticket *observation = nullptr) {
  if (ret.hasError()) {
    if (ret.error().code() != MetaCode::kNotFound) {
      XLOGF(INFO,
            "  handle_error({}, {}, pid={}, cmdline={})",
            ret.error().code(),
            ret.error().message(),
            fuse_req_ctx(req)->pid,
            proc_cmdline(fuse_req_ctx(req)->pid));
    } else {
      XLOGF(OP_LOG_LEVEL,
            "  handle_error({}, {}, pid={})",
            ret.error().code(),
            ret.error().message(),
            fuse_req_ctx(req)->pid);
    }
    int err = StatusCode::toErrno(ret.error().code());
    auto userInfo = d.requestUserInfo(req);
    if (entry && ret.error().code() == MetaCode::kNotFound &&
        d.userConfig.getConfig(userInfo).negative_timeout() != 0) {
      fuse_entry_param e;
      memset(&e, 0, sizeof(e));
      e.entry_timeout = d.userConfig.getConfig(userInfo).negative_timeout();
      observedReplyEntry(req, &e, observation);
    } else {
      observedReplyError(req, err, observation);
    }
  }
}

CoTask<std::shared_ptr<RcInode>> inodeOf(InodeId ino) {
  auto lock = co_await d.inodesMutex.co_scoped_lock_shared();
  auto it = d.inodes.find(ino);
  co_return it != d.inodes.end() ? it->second : std::shared_ptr<RcInode>();
}

CoTask<std::shared_ptr<RcInode>> inodeOf(struct fuse_file_info &fi, InodeId ino) {
  if (fi.fh && ((FileHandle *)fi.fh)->rcinode) {
    co_return ((FileHandle *)fi.fh)->rcinode;
  }
  co_return co_await inodeOf(ino);
}

void prepareFileOpen(const UserInfo &user,
                     std::shared_ptr<RcInode> inode,
                     struct fuse_file_info &fi,
                     std::unique_ptr<meta::client::WriteLease> lease = nullptr) {
  const auto &config = d.userConfig.getConfig(user);
  fi.direct_io = (fi.flags & O_DIRECT) || (!config.enable_read_cache() && !(fi.flags & O_NONBLOCK));
  XLOGF(DBG, "{}opened in o direct mode", fi.flags & O_DIRECT ? "" : "not ");
  auto readSession = d.config->read_sessions().enable() ? d.readSessions.pin(inode->inode.load()->inode.id)
                                                        : ReadSessionRegistry::Pin{};
  auto userOpen = inode->userOpens.open(user.uid, fi.flags);
  fi.fh = (uintptr_t)(new FileHandle{std::move(inode),
                                     (bool)(fi.flags & O_DIRECT),
                                     std::move(lease),
                                     nullptr,
                                     std::move(readSession),
                                     (bool)fi.direct_io,
                                     std::move(userOpen)});
  fi.parallel_direct_writes = true;
  fi.keep_cache = config.file_keep_cache();
}

// The one dispatch entry of directory *content* operations - lookup/
// readdir(plus)/create/unlink/symlink/rename-into and the mknod/mkdir/link
// bans - over both dispatch layers:
//   {node, *}      the serving node: a tag-dispatched virtual dir or a
//                  content-claimed real dir (one materialized-snapshot
//                  lookup + the pure virtNodeOfInode predicate, no RPC;
//                  during the narrow forget race a claimed dir may
//                  come back unclaimed - the meta path bottoms that out)
//   {null, true}   an unassigned virtual id: never leak it to the meta
//                  service (ENOENT/EPERM per operation)
//   {null, false}  a plain real dir: the normal meta path
// Identity operations of the dir itself (getattr/setattr/rename/statfs)
// must NOT use this: a content-claimed dir is a real inode whose identity
// stays on the meta path - those handlers dispatch on ino.isVirt() alone.
struct DirContentNode {
  VirtNode *node = nullptr;
  bool virtId = false;
};

CoTask<DirContentNode> dirContentNodeOf(InodeId parent) {
  if (parent.isVirt()) {
    co_return DirContentNode{virtNodeOf(parent), true};
  }
  // blob dirs are the only content-claiming nodes so far, so with the gate
  // off no real inode can be claimed - skip the inode-table lock on this
  // hot path (every lookup runs through here). Revisit when another node
  // claims inodes by content.
  if (!d.blobDirActive()) {
    co_return DirContentNode{};
  }
  auto pi = co_await inodeOf(parent);
  co_return DirContentNode{pi ? virtNodeOfInode(pi->inode.load()->inode) : nullptr, false};
}

CoTryTask<ssize_t> flushBuf(const flat::UserInfo &user,
                            const std::shared_ptr<RcInode> &pi,
                            const off_t off,
                            storage::client::IOBuffer &memh,
                            const size_t len,
                            bool flushAll,
                            BufferFlush *buffer = nullptr) {
  static auto mountName = d.fuseRemountPref.value_or(d.fuseMountpoint).native();

  static monitor::LatencyRecorder overallLatency("fuse.piov.overall.write",
                                                 monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder prepareLatency("fuse.piov.prepare.write",
                                                 monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder submitLatency("fuse.piov.submit.write",
                                                monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder completeLatency("fuse.piov.complete.write",
                                                  monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder ioSizeDist("fuse.piov.io_size.write",
                                                  monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::CountRecorder bwCount("fuse.piov.bw", monitor::TagSet{{monitor::TagKey::kMountName, mountName}});

  std::vector<ssize_t> res(1);
  auto uids = std::to_string(user.uid);

  auto begin = co_await pi->beginWrite(user, *d.metaClient, off, len);
  if (begin.hasError()) {
    if (buffer && buffer->dropOnFailure) {
      co_await pi->finishWrite(user, WriteTicket(), off, 0, buffer, false);
    }
    CO_RETURN_ERROR(begin);
  }
  auto ticket = std::move(*begin);
  if (buffer) {
    buffer->truncateVer = ticket.truncateVer();
  }
  size_t done = 0;
  auto inode = pi->inode.load()->inode;
  do {
    auto start = SteadyClock::now(), overallStart = start;

    ioSizeDist.addSample(len - done, monitor::TagSet{{monitor::TagKey::kUid, uids}});

    res[0] = 0;
    PioV ioExec(*d.storageClient, d.userConfig.getConfig(user).chunk_size_limit(), res);
    auto retAdd = ioExec.addWrite(0, inode, off + done, len - done, memh.data() + done, memh);
    if (retAdd.hasError()) {
      // This batch has not reached storage. A call that wrote nothing and keeps its buffer had no effect, keeping the
      // hint. Otherwise this is a failed write even after earlier batches landed: a full buffer of a copy loop ends
      // with part of a write not acknowledged yet.
      if (done || (buffer && buffer->dropOnFailure)) {
        co_await pi->finishWrite(user, std::move(ticket), off, done, buffer, false);
      }

      CO_RETURN_ERROR(retAdd);
    }

    auto now = SteadyClock::now();
    prepareLatency.addSample(now - start, monitor::TagSet{{monitor::TagKey::kUid, uids}});
    start = now;

    auto retExec = co_await ioExec.executeWrite(user, d.config->storage_io().write());
    now = SteadyClock::now();
    submitLatency.addSample(now - start, monitor::TagSet{{monitor::TagKey::kUid, uids}});
    if (retExec.hasError()) {
      co_await pi->finishWrite(user, std::move(ticket), off, -1, buffer, false);
      CO_RETURN_ERROR(retExec);
    }

    ioExec.finishIo(true);

    now = SteadyClock::now();
    completeLatency.addSample(now - start, monitor::TagSet{{monitor::TagKey::kUid, uids}});
    overallLatency.addSample(now - overallStart, monitor::TagSet{{monitor::TagKey::kUid, uids}});

    if (res[0] < 0) {
      XLOGF(ERR, "  hf3fs_write error, ino {}, size {}, off {}, err {}", inode.id, len, off, res[0]);
      co_await pi->finishWrite(user, std::move(ticket), off, -1, buffer, false);
      co_return makeError(-res[0], "hf3fs_write error");
    } else {
      XLOGF(DBG, "flushed {} bytes", res[0]);
      done += res[0];
    }

    bwCount.addSample(res[0], monitor::TagSet{{monitor::TagKey::kUid, uids}});
  } while (flushAll && done < len);

  // success
  co_await pi->finishWrite(user, std::move(ticket), off, done, buffer, true);

  co_return done;
}

// Write out the buffer; the caller holds the IO gate and wbMtx. ackedEnd: the end of its acknowledged data
// (BufferFlush). Afterwards the buffer is empty, unless the flush failed and keepOnFailure. Returns the truncate
// version the data were written at.
CoTryTask<uint64_t> flushWriteBuffer(const flat::UserInfo &user,
                                     const std::shared_ptr<RcInode> &pi,
                                     InodeWriteBuf &wb,
                                     uint64_t ackedEnd,
                                     bool keepOnFailure) {
  BufferFlush flush{.ackedEnd = ackedEnd, .dropOnFailure = !keepOnFailure, .pendingFinish = wb.pendingFinish};
  auto res = co_await flushBuf(user, pi, wb.off, *wb.memh, wb.len, true, &flush);
  if (res.hasError() && keepOnFailure) {
    CO_RETURN_ERROR(res);
  }
  wb.len = 0;
  wb.pendingFinish = 0;
  if (res.hasError() && ackedEnd) {
    pi->droppedWriteError.record(res.error());
  }
  CO_RETURN_ON_ERROR(res);
  co_return flush.truncateVer;
}

// As above, dropping the buffer on failure and replying the error.
CoTask<std::optional<uint64_t>> flushWriteBuffer(fuse_req_t req,
                                                 const std::shared_ptr<RcInode> &pi,
                                                 InodeWriteBuf &wb,
                                                 uint64_t ackedEnd,
                                                 MetadataRequestObserver::Ticket *observation = nullptr) {
  auto userInfo = d.requestUserInfo(req);
  auto result = co_await withRequestInfo(req, flushWriteBuffer(userInfo, pi, wb, ackedEnd, false));
  if (result.hasError()) {
    handle_error(req, result, false, observation);
    co_return std::nullopt;
  }
  co_return *result;
}

CoTask<ssize_t> flushBuf(fuse_req_t req,
                         const std::shared_ptr<RcInode> &pi,
                         const off_t off,
                         storage::client::IOBuffer &memh,
                         const size_t len,
                         bool flushAll,
                         MetadataRequestObserver::Ticket *observation = nullptr) {
  auto userInfo = d.requestUserInfo(req);
  auto result = co_await withRequestInfo(req, flushBuf(userInfo, pi, off, memh, len, flushAll));
  if (result.hasError()) {
    handle_error(req, result, false, observation);
    co_return -1;
  } else {
    co_return *result;
  }
}

enum class SyncType {
  Lookup,
  GetAttr,
  PeriodSync,
  Flush,
  DataSync,
  Fsync,
  ForceFsync,
};

std::string_view syncTypeName(SyncType type) {
  switch (type) {
    case SyncType::Lookup:
      return "lookup";
    case SyncType::GetAttr:
      return "getattr";
    case SyncType::PeriodSync:
      return "periodic_sync";
    case SyncType::Flush:
      return "flush";
    case SyncType::DataSync:
      return "fdatasync";
    case SyncType::Fsync:
      return "fsync";
    case SyncType::ForceFsync:
      return "force_fsync";
  }
  return "unknown";
}

// The result of sync() and close(). With needExclusive nothing was sent: the length has no hint, and the caller must
// retry holding the IO gate exclusively. Meta then takes the length from storage, which would count blocks of this
// mount's writes still in flight before they are acknowledged; every local write holds the gate shared until its
// acknowledged end is recorded.
struct SyncOutcome {
  std::optional<Inode> inode;  // the committed inode; none if clean
  uint64_t replyLength = 0;    // its length for an attribute reply
  bool needExclusive = false;
};

// The length hint of HF3FS_IOC_FSYNC, which must cover the writes of every client, not only those this mount's write
// hint records. The caller holds the IO gate exclusively, so storage holds no unacknowledged write of this mount.
// The fresh stat supplies the dynStripe that bounds the chains to query and the truncate version of the result. Without
// a hint Meta queries storage itself: on any failure, and when storage holds less than the stat length, since only
// Meta's own query may shorten the length.
CoTask<std::optional<meta::VersionedLength>> forceFsyncLengthHint(const flat::UserInfo &userInfo, InodeId inodeId) {
  // tag=hinted, or why Meta was left to query.
  static monitor::CountRecorder outcome("fuse.force_fsync_length_hint");
  auto fallback = [&](std::string_view reason, const auto &detail) -> std::optional<meta::VersionedLength> {
    XLOGF(WARN, "force fsync of {} leaves the length query to meta, {}: {}", inodeId, reason, detail);
    outcome.addSample(1, {{monitor::TagKey::kTag, std::string(reason)}});
    return std::nullopt;
  };

  auto stat = co_await d.metaClient->stat(userInfo, inodeId, std::nullopt, false);
  if (stat.hasError()) co_return fallback("stat_failed", stat.error());
  auto length = co_await d.metaClient->queryLength(userInfo, *stat);
  if (length.hasError()) co_return fallback("query_failed", length.error());
  const auto current = stat->asFile().getVersionedLength();
  if (*length < current.length) co_return fallback("shorter", fmt::format("{} < {}", *length, current));
  outcome.addSample(1, {{monitor::TagKey::kTag, "hinted"}});
  co_return meta::VersionedLength{*length, current.truncateVer};
}

// exclusive: the caller holds the IO gate exclusively.
CoTryTask<SyncOutcome> sync(flat::UserInfo userInfo,
                            RcInode &inode,
                            SyncType type,
                            bool exclusive,
                            bool skipIfClean = true) {
  // Counts meta sync RPCs actually issued, by reason; calls short-cut
  // by the syncver >= writever check below are not counted.
  static monitor::CountRecorder metaSyncCount("fuse.meta_sync");
  // DataSyncs that let Meta defer the EOF, by what selected the policy (tag=manual|auto).
  static monitor::CountRecorder lazyEofDataSync("fuse.meta_sync.lazy_eof");

  // A concurrent FLUSH, periodic sync or stat fallback waits here and then finds this write time
  // committed instead of sending it again.
  auto syncLock = co_await inode.syncMtx.co_scoped_lock();
  std::optional<UtcTime> mtime;
  uint64_t syncver, writever, smallAppends;
  const bool dataSync = type == SyncType::DataSync;
  bool fsync, timeNeutral;
  std::optional<meta::VersionedLength> hint;
  auto inodeId = inode.inode.load()->inode.id;
  {
    auto guard = co_await inode.dynamicAttr.coSharedLock();
    auto force = type == SyncType::ForceFsync;
    fsync = force || type == SyncType::Fsync || type == SyncType::Flush || dataSync;
    syncver = dataSync ? guard->dataSynced : fsync ? guard->fsynced : guard->synced;
    writever = guard->written;
    mtime = guard->mtime;
    timeNeutral = guard->timeNeutral();
    smallAppends = guard->smallAppends.streak;
    if (!force && skipIfClean && syncver >= writever) {
      XLOGF_IF(FATAL, syncver > writever, "{}, {} > {}", inodeId, syncver, writever);
      co_return SyncOutcome{};
    }
    hint = (fsync && (force || !d.config->fsync_length_hint())) ? std::optional<meta::VersionedLength>()
                                                                : guard->hintLength;
    if (!hint && !exclusive) {
      co_return SyncOutcome{.inode = std::nullopt, .replyLength = 0, .needExclusive = true};
    }
  }
  if (type == SyncType::ForceFsync && d.config->force_fsync_client_length_hint()) {
    hint = co_await forceFsyncLengthHint(userInfo, inodeId);
  }

  metaSyncCount.addSample(1,
                          {{monitor::TagKey::kInstance, std::string(syncTypeName(type))},
                           {monitor::TagKey::kUid, folly::to<std::string>(userInfo.uid.toUnderType())}});

  auto flags = meta::client::SyncFlags::kUpdateLength;
  if (timeNeutral) flags |= meta::client::SyncFlags::kTimeNeutral;
  if (dataSync) {
    flags |= meta::client::SyncFlags::kDataOnly;
    // The ioctl and the detected write pattern select the same policy; Meta decides.
    const bool manual = inode.allowLazyEof.load(std::memory_order_relaxed);
    const auto &config = d.userConfig.getConfig(userInfo);
    if (manual || (config.auto_lazy_eof() && smallAppends >= config.auto_lazy_eof_min_appends())) {
      flags |= meta::client::SyncFlags::kAllowLazyEof;
      lazyEofDataSync.addSample(1, {{monitor::TagKey::kTag, manual ? "manual" : "auto"}});
    }
  }
  auto issuedAt = SteadyClock::now();
  auto res = co_await d.metaClient->sync(userInfo, inodeId, flags, inode.readAtime.latestRead(), mtime, hint);
  if (type != SyncType::GetAttr && type != SyncType::Lookup) {
    // NOTE: shouldn't call inval inode during get_attr or lookup, otherwise fuse may think the result of get_attr or
    // lookup is invalid.
    notify_inval_inode(inode.inode.load()->inode.id);
  }
  if (res.hasError()) {
    // Metadata failure does not invalidate already acknowledged storage writes.
    // Keep the hint and dirty counters so a retry (or release) can reuse them.
    if (shouldRetrySyncInBackground(res.error())) {
      (co_await d.dirtyInodes.coLock())->insert(inodeId);
    }
    CO_RETURN_ERROR(res);
  } else {
    // sync success
    XLOGF_IF(FATAL, !res->stat.isFile(), "not file but sync success, {}", res->stat);
    uint64_t replyLength;
    if (dataSync) {
      replyLength = co_await inode.updateDataSync(res->stat, writever, res->timesCommitted, mtime);
      if (!res->timesCommitted) {
        // Length-only success still owes a full metadata commit, even if no further writes occur.
        (co_await d.dirtyInodes.coLock())->insert(inodeId);
      }
    } else {
      replyLength = co_await inode.update(res->stat, writever, fsync, mtime);
    }
    // A local write hint can lag a length already observed from another writer.
    // Publish the acknowledged length at the newest confirmed truncate version,
    // rather than replacing the cached inode with a smaller same-version reply.
    co_await inode.mergeConfirmedStat(res->stat);
    inode.storeInodeSnapshot(res->stat, issuedAt);
    co_return SyncOutcome{.inode = std::move(res->stat), .replyLength = replyLength};
  }
}

// The lease is consumed unless the outcome needs the gate held exclusively.
CoTryTask<SyncOutcome> close(flat::UserInfo userInfo,
                             RcInode &inode,
                             std::unique_ptr<meta::client::WriteLease> &lease,
                             bool exclusive) {
  auto syncLock = co_await inode.syncMtx.co_scoped_lock();
  std::optional<UtcTime> mtime;
  std::optional<meta::VersionedLength> hint;
  uint64_t syncver, writever;
  bool timeNeutral = false;
  const bool readonly = d.userConfig.readonly(userInfo);
  {
    auto guard = co_await inode.dynamicAttr.coSharedLock();
    syncver = guard->fsynced;
    writever = guard->written;
    if (!readonly) {
      mtime = guard->mtime;
      timeNeutral = guard->timeNeutral();
    }
    if (!readonly && d.config->fsync_length_hint()) {
      hint = guard->hintLength;
    }
  }
  auto updateLength = !readonly && writever > syncver;
  if (updateLength && !hint && !exclusive) {
    co_return SyncOutcome{.inode = std::nullopt, .replyLength = 0, .needExclusive = true};
  }

  auto issuedAt = SteadyClock::now();
  auto res = co_await d.metaClient->closeV2(userInfo,
                                            std::move(lease),
                                            updateLength,
                                            inode.readAtime.latestRead(),
                                            mtime,
                                            hint,
                                            updateLength && timeNeutral);
  if (updateLength) {
    notify_inval_inode(inode.inode.load()->inode.id);
  }
  if (res.hasError()) {
    // Closing only changes metadata; a failed close leaves the write hint usable. The background
    // closer only ends the session, so this mount commits the length and write time: pendingCommits
    // keeps the RcInode past FORGET and is synced even with periodic sync disabled.
    if (updateLength && shouldOwnFailedClose(res.error())) {
      auto id = inode.inode.load()->inode.id;
      (co_await d.pendingCommits.coLock())->insert(id);
      (co_await d.dirtyInodes.coLock())->insert(id);
    }
    CO_RETURN_ERROR(res);
  } else {
    if (updateLength) {
      co_await inode.update(*res, writever, true, mtime);
    } else {
      co_await inode.update(*res, 0, false, mtime);
    }
    co_await inode.mergeConfirmedStat(*res);
    inode.storeInodeSnapshot(*res, issuedAt);
    syncLock.unlock();
    co_await inode.clearDirtyIfClean(d.dirtyInodes);
  }

  co_return SyncOutcome{.inode = std::move(*res)};
}

// close() on a path that holds no IO gate, taking it exclusively when the length has no hint.
CoTryTask<void> closeUngated(flat::UserInfo userInfo, RcInode &inode, std::unique_ptr<meta::client::WriteLease> lease) {
  auto res = co_await close(userInfo, inode, lease, false);
  if (!res.hasError() && res->needExclusive) {
    auto ioLock = co_await inode.ioGate.mutex.co_scoped_lock();
    res = co_await close(userInfo, inode, lease, true);
  }
  CO_RETURN_ON_ERROR(res);
  co_return Void{};
}

#ifndef FUSE_READ_ONLY
// The caller holds the IO gate. A failed flush keeps the buffer, so the writer's FLUSH still reports it.
CoTryTask<void> flushWriteBuf(flat::UserInfo userInfo, const std::shared_ptr<RcInode> &owner) {
  auto lock = co_await owner->wbMtx.co_scoped_lock();
  if (auto wb = owner->writeBuf; wb && wb->len) {
    CO_RETURN_ON_ERROR(co_await flushWriteBuffer(userInfo, owner, *wb, wb->off + wb->len, true));
  }
  co_return Void{};
}
#endif

// Own the IO gate through buffer flushing, storage mutation, and cache publication.
// Callers must not hold the IO gate; flushBuf does not acquire it recursively.
CoTryTask<Inode> truncate(flat::UserInfo userInfo,
                          const std::shared_ptr<RcInode> &owner,
                          size_t length,
                          const meta::client::OpenResult *opened = nullptr) {
  auto &inode = *owner;
  InodeIoGate::TruncateLock truncateLock = co_await inode.ioGate.mutex.co_scoped_lock();
  {
    auto lock = co_await inode.wbMtx.co_scoped_lock();
    if (auto wb = inode.writeBuf; wb && wb->len) {
      auto flushed = co_await flushWriteBuffer(userInfo, owner, *wb, wb->off + wb->len, false);
      if (flushed.hasError()) co_return makeError(flushed.error());
    }
  }
  auto inodeId = inode.inode.load()->inode.id;
  uint64_t writever;
  std::optional<Inode> truncateInode;
  // A truncate is a time event of its own, also at the same length, sampled from the client's local clock.
  auto syncLock = co_await inode.syncMtx.co_scoped_lock();
  auto mtime = UtcClock::now();
  {
    auto attr = co_await inode.dynamicAttr.coSharedLock();
    writever = attr->written;
    if (opened) {
      truncateInode = opened->inode;
      // Flushing buffered writes may have extended the stripe after open returned.
      // Include that locally confirmed extent without issuing another stat; zero
      // means the full layout rather than an empty stripe.
      auto &stripe = truncateInode->asFile().dynStripe;
      stripe = stripe && attr->dynStripe ? std::max(stripe, attr->dynStripe) : 0;
    }
  }
  // Direct reads overlapping the storage changes below read again holding the gate shared.
  TruncateGuard truncating(inode.directRead);
  auto issuedAt = SteadyClock::now();
  bool dataMayHaveChanged = false;
  auto token = opened ? opened->exclusiveWriteToken : std::nullopt;
  if (!token && d.config->sessionless_write().trust_length() && sessionlessWrite(inode)) {
    // This mount claims to be the file's only writer; Meta trusts it at a matching truncate version.
    token = Uuid::zero();
  }
  auto res =
      co_await (opened ? d.metaClient->truncate(userInfo, *truncateInode, length, token, &dataMayHaveChanged, mtime)
                       : d.metaClient->truncate(userInfo, inodeId, length, &dataMayHaveChanged, mtime, token));
  if (res.hasError()) {
    co_await inode.finishTruncateFailure(userInfo, dataMayHaveChanged, mtime);
    truncating.end();
  } else {
    // As sync and close do: a close racing this truncate (ftruncate on another thread, or open(O_TRUNC),
    // which holds no inode lock) finds the writes committed and returns without invalidating.
    // The kernel must also drop GETATTR replies sampled before the truncate: page cache reads are not
    // replied short, so they would not shrink an i_size such a reply restored.
    notify_inval_inode(inodeId);
    co_await inode.update(*res, writever, true);
    inode.storeInodeSnapshot(*res, issuedAt);
    truncating.end();
    syncLock.unlock();
    co_await inode.clearDirtyIfClean(d.dirtyInodes);
  }
  co_return res;
}

CoTask<bool> flushAndSync(fuse_req_t req,
                          fuse_ino_t fino,
                          int flushOnly,
                          SyncType syncType,
                          struct fuse_file_info *fi,
                          struct fuse_entry_param *e = nullptr,
                          MetadataRequestObserver::Ticket *observation = nullptr) {
  auto ino = real_ino(fino);

  struct fuse_file_info fi2 {};
  if (!fi) {
    fi = &fi2;
  }

  auto pi = co_await inodeOf(*fi, ino);
  if (!pi || !pi->inode.load()->inode.isFile()) {
    co_return true;
  }

  auto userInfo = d.requestUserInfo(req);
  auto issync = syncType != SyncType::Lookup && syncType != SyncType::GetAttr;
  // These commits take the length from storage (see SyncOutcome); others find out in sync() whether they do.
  auto exclusive =
      !flushOnly && (syncType == SyncType::ForceFsync ||
                     ((syncType == SyncType::Fsync || syncType == SyncType::Flush || syncType == SyncType::DataSync) &&
                      !d.config->fsync_length_hint()));
  while (true) {
    InodeIoGate::WriteLock sharedLock;
    InodeIoGate::TruncateLock exclusiveLock;
    if (exclusive) {
      exclusiveLock = co_await pi->ioGate.mutex.co_scoped_lock();
    } else {
      sharedLock = co_await pi->ioGate.mutex.co_scoped_lock_shared();
    }
    if (d.userConfig.readonly(userInfo)) {
      auto lock = co_await pi->wbMtx.co_scoped_lock();
      if (pi->writeBuf && pi->writeBuf->len) {
        fuse_reply_err(req, EROFS);
        co_return false;
      }
    }
    if (issync || d.userConfig.getConfig(userInfo).flush_on_stat()) {
      auto lock = co_await pi->wbMtx.co_scoped_lock();
      auto wb = pi->writeBuf;
      auto flushed = !wb || !wb->len || co_await flushWriteBuffer(req, pi, *wb, wb->off + wb->len, observation);
      std::optional<Status> dropped;
      // Checked also after a failed flush, so that fsync does not return the same error twice. An interrupted fsync is
      // repeated by the caller, so the error is kept for that call.
      if (auto *fh = issync ? (FileHandle *)fi->fh : nullptr) {
        dropped = pi->droppedWriteError.check(fh->droppedWriteErrorSeen);
        const bool interrupted = !flushed && dropped && StatusCode::toErrno(dropped->code()) == EINTR;
        if (syncType != SyncType::Flush && !interrupted) {
          fh->droppedWriteErrorSeen = pi->droppedWriteError.count();
        }
      }
      if (!flushed) {
        XLOGF(DBG, "flush buf failed");
        co_return false;
      }
      if (dropped) {
        // The error came from another request, so its EINTR or EACCES would be wrong here.
        XLOGF(INFO, "ino {} lost buffered writes, returned to pid {}: {}", ino, fuse_req_ctx(req)->pid, *dropped);
        observedReplyError(req, DroppedWriteError::toErrno(*dropped), observation);
        co_return false;
      }
    }

    if (flushOnly) {  // no need to recalc file size on meta side
      XLOGF(DBG, "flush only, no need to sync");
      co_return true;
    }

    if (syncType != SyncType::DataSync) {
      (co_await d.dirtyInodes.coLock())->erase(ino);
    }
    auto res = co_await withRequestInfo(req, sync(userInfo, *pi, syncType, exclusive));
    if (res.hasError()) {
      handle_error(req, res, false, observation);
      co_return false;
    }
    if (res->needExclusive) {
      exclusive = true;
      continue;
    }
    if (syncType == SyncType::DataSync) {
      co_await pi->clearDirtyIfClean(d.dirtyInodes);
    }
    if (res->inode && e) {
      co_await pi->mergeLocalTimes(*res->inode, d.config->time_granularity());
      res->inode->asFile().length = res->replyLength;
      fillLinuxStat(e->attr, *res->inode);
    }
    co_return true;
  }
}

// merge_on_stat mode: serve getattr/lookup by merging locally tracked dirty attributes into the
// freshly stat-ed inode instead of issuing a meta sync (an FDB write). Falls back to a real meta
// sync when the local state can't prove the file length (see RcInode::mergeStat). The fallback
// must issue one logical sync even if a background sync has just made the inode clean: the original
// stat result may be stale. Merge only confirmed metadata into its reply, without retrying for
// writes completed after the captured write generation. Locally merged dirty writes remain queued
// for periodic sync. Returns false if an error reply has already been sent.
// replyLength: the attribute reply length from the update with the stat result; replaced by that of the fallback.
CoTask<bool> statMergeOrSync(fuse_req_t req,
                             SyncType syncType,
                             RcInode &pi,
                             Inode &statResult,
                             uint64_t &replyLength,
                             MetadataRequestObserver::Ticket *observation = nullptr) {
  static monitor::CountRecorder statMergeCount("fuse.stat_merge");

  if (co_await pi.mergeStat(statResult, d.config->time_granularity())) {
    statMergeCount.addSample(1, {{monitor::TagKey::kInstance, "merged"}});
    co_return true;
  }
  statMergeCount.addSample(1, {{monitor::TagKey::kInstance, "sync_fallback"}});

  auto userInfo = d.requestUserInfo(req);
  (co_await d.dirtyInodes.coLock())->erase(statResult.id);
  // Without a hint the sync takes the length from storage and needs the IO gate held exclusively (see SyncOutcome);
  // otherwise it holds no gate.
  auto exclusive = !(co_await pi.dynamicAttr.coSharedLock())->hintLength.has_value();
  Result<SyncOutcome> res = makeError(StatusCode::kUnknown);
  while (true) {
    InodeIoGate::TruncateLock exclusiveLock;
    if (exclusive) {
      exclusiveLock = co_await pi.ioGate.mutex.co_scoped_lock();
    }
    // Only disable the clean-inode shortcut; this is not ForceFsync and still
    // permits the normal length hint to avoid a storage scan.
    res = co_await withRequestInfo(req, sync(userInfo, pi, syncType, exclusive, false /* skipIfClean */));
    if (res.hasError() || !res->needExclusive) {
      break;
    }
    exclusive = true;
  }
  if (res.hasError()) {
    handle_error(req, res, false, observation);
    co_return false;
  }
  XLOGF_IF(FATAL, !res->inode, "stat fallback sync returned no inode for {}", statResult.id);
  statResult = std::move(*res->inode);
  replyLength = res->replyLength;
  co_await pi.mergeConfirmedStat(statResult);
  co_await pi.mergeLocalTimes(statResult, d.config->time_granularity());
  co_return true;
}

// how many entries one meta list RPC returns; the streaming listing below
// materializes this many at a time instead of walking the whole directory
static constexpr int32_t kMetaListPageSize = 256;

// Whether a new listing walks the directory a page at a time (true) or pulls all
// of it before the first reply (false, the old behaviour). Read per listing, so
// a hot update applies to the next readdir without restarting the daemon.
bool incrementalListdirEnabled() { return !d.config || d.config->enable_incremental_listdir(); }

// materialize more of a real directory listing into its streaming state.
// resumes from state.nextCursor, appends in meta listing order, and advances the
// cursor; sets exhausted when the meta service reports no further pages.
//
// With incremental listings the caller materializes one page and comes back for
// more only when an offset walks past what is there. Otherwise the whole
// directory is pulled here, before the reply, exactly as the old snapshot did.
// Which one applies is fixed on the state when the listing is created, so a hot
// update never changes the behaviour of a listing in progress.
//
// replies the error and returns false on failure.
CoTask<bool> appendMetaDirPage(fuse_req_t req, InodeId ino, const UserInfo &userInfo, ReaddirState &state) {
  // A page that is not the last must carry entries, or resuming from it could
  // never advance the cursor and we would replay the same RPC forever. The meta
  // service guarantees this (List.cc keeps more false for an empty page); treat
  // a violation as the end of the listing rather than spinning on it.
  for (bool more = true; more;) {
    auto issuedAt = SteadyClock::now();
    auto ret = co_await withRequestInfo(
        req,
        d.metaClient->list(userInfo, ino, std::nullopt, state.nextCursor, kMetaListPageSize, false));
    if (ret.hasError()) {
      handle_error(req, ret);
      if (!state.incremental) {
        // An eager listing promises one whole snapshot before its first reply,
        // and a failed pull leaves no reply behind, so drop the prefix and let
        // the retry list from the beginning - the same all-or-nothing snapshot
        // the old listMetaDir took. An incremental listing must keep its
        // prefix: offsets already handed to the kernel are pinned to it.
        const size_t keep = ino == InodeId::root() ? 1 : 0;  // the seeded virtDir
        state.reset(keep);
      }
      co_return false;
    }

    more = ret->more && !ret->entries.empty();
    state.appendPage(std::move(ret->entries), issuedAt);
    if (state.incremental) {
      // stop after one page; the next call resumes from the cursor
      state.exhausted = !more;
      break;
    }
    if (!more) {
      state.exhausted = true;
      break;
    }
    state.nextCursor = state.entries.back().name;
  }

  if (state.exhausted) {
    state.nextCursor.clear();
  } else {
    // the cursor is the name of the last entry returned, which is where the
    // next page resumes
    state.nextCursor = state.entries.back().name;
  }

  co_return true;
}

// grow a handle's listing until the entry at `target` exists or the meta
// service runs out of pages, then hand back the state. callers pass target ==
// the offset they are about to serve, so paging stays tied to how far the
// caller walked and a huge directory is never listed in one go. `target` is a
// hint, not a guarantee: the listing can end early.
//
// the map lock only guards the lookup/insert; the per-state mutex taken
// afterwards serializes page materialization, so concurrent getdents64 on one
// handle extend the listing exactly once while other handles proceed
// independently. the state is returned by shared_ptr, so a concurrent
// releasedir dropping it from the map cannot pull it out from under a caller
// still paging through it. replies the error on failure and returns nullptr.
CoTask<std::shared_ptr<ReaddirState>> ensureReaddirState(fuse_req_t req,
                                                         uint64_t did,
                                                         InodeId ino,
                                                         const UserInfo &userInfo,
                                                         size_t target) {
  std::shared_ptr<ReaddirState> state;
  {
    auto lock = co_await d.readdirResultsMutex.co_scoped_lock();
    auto it = d.readdirResults.find(did);
    if (it == d.readdirResults.end()) {
      auto fresh = std::make_shared<ReaddirState>();
      // the mode is fixed for the life of the listing: a hot update applies to
      // the next readdir, not to this one half-way through
      fresh->incremental = incrementalListdirEnabled();
      if (ino == InodeId::root()) {
        // the virtual entry is fixed, not paged: seed it so the first reply
        // already reports it and nothing has to inject it later
        fresh->entries.push_back(
            DirEntry(ino, virtDir, {virtDirInode.id, virtDirInode.data().getType(), virtDirInode.data().acl}));
      }
      it = d.readdirResults.emplace(did, std::move(fresh)).first;
    }
    state = it->second;  // owning copy: releasedir may drop the map entry
  }

  // An eager listing must be complete before its first reply, so page until the
  // state says exhausted; a failed pull resets it (see appendMetaDirPage), so
  // this also drives the retry into a fresh full listing rather than handing out
  // the prefix that happened to arrive. An incremental listing only needs the
  // entry at `target`, and a failed page keeps its cursor for the retry.
  //
  // A listing holding nothing but the seeded root entry has not fetched a page
  // yet: page once so the first reply carries real entries too, even though
  // index 0 already exists. After that, entries[target] exists iff
  // entries.size() > target, for root and non-root alike.
  const size_t seeded = ino == InodeId::root() ? 1 : 0;
  auto stateLock = co_await state->mutex.co_scoped_lock();
  while (!state->exhausted &&
         (!state->incremental || state->entries.size() <= target || state->entries.size() == seeded)) {
    if (!co_await appendMetaDirPage(req, ino, userInfo, *state)) {
      co_return nullptr;
    }
  }
  co_return state;
}

// take (once) the listing snapshot of a virtual dir onto its dir handle and
// hand back an owning reference for the caller to page. `node` is the dir's
// serving node - tag-dispatched for virtual ids, content-dispatched for real
// dirs a node claims (null lists empty rather than leak an unassigned id to
// the meta service). concurrent first calls may race to list, but only the
// first snapshot lands (compare-exchange), so every offset continuation on
// the handle pages the same listing and no reader ever sees the snapshot
// swapped out from under it; a losing snapshot dies right here, returning
// whatever per-entry state it held (the VirtEntries deleter contract, see
// VirtNode.h). replies the error and returns nullptr on failure
CoTask<VirtEntries> ensureVirtEntries(fuse_req_t req,
                                      DirHandle &dh,
                                      InodeId ino,
                                      VirtNode *node,
                                      const UserInfo &userInfo) {
  if (auto snapshot = dh.virtEntries.load()) {
    co_return snapshot;
  }
  VirtEntries listed;
  if (node) {
    auto res = co_await node->list(ino, userInfo);
    if (res.hasError()) {
      handle_error(req, res);
      co_return nullptr;
    }
    listed = std::move(*res);
  } else {
    listed = std::make_shared<std::vector<VirtEntry>>();
  }
  VirtEntries expected;
  if (dh.virtEntries.compare_exchange_strong(expected, listed)) {
    co_return listed;
  }
  co_return expected;  // a concurrent first call beat us; page its snapshot
}

std::string getCString(const char *cstr, size_t maxlen) {
  auto len = strnlen(cstr, maxlen);
  return std::string(cstr, len);
}

}  // namespace

CoTryTask<WriteTicket> RcInode::beginWrite(flat::UserInfo userInfo,
                                           meta::client::MetaClient &meta,
                                           uint64_t offset,
                                           uint64_t length) {
  auto pinode = inode.load()->inode;
  auto stripe = pinode.asFile().layout.stripeForEndOffset(offset + length);
  {
    auto guard = co_await dynamicAttr.coSharedLock();
    if (!guard->dynStripe || guard->dynStripe >= stripe) {
      // don't need update dynamic stripe
      co_return WriteTicket::start(directRead, guard->confirmedLength.truncateVer);
    }
  }

  // only allow 1 task extend stripe
  co_await extendStripeLock.co_lock();
  SCOPE_EXIT { extendStripeLock.unlock(); };
  {
    // check stripe again
    auto guard = co_await dynamicAttr.coSharedLock();
    if (!guard->dynStripe || guard->dynStripe >= stripe) {
      // don't need update dynamic stripe
      co_return WriteTicket::start(directRead, guard->confirmedLength.truncateVer);
    }
  }

  auto res = co_await meta.extendStripe(userInfo, pinode.id, stripe);
  CO_RETURN_ON_ERROR(res);

  auto guard = co_await dynamicAttr.coLock();
  guard->update(*res);
  publishBound(*guard);
  if (guard->dynStripe && guard->dynStripe < stripe) {
    XLOGF(DFATAL, "after extend stripe, {} < {}", guard->dynStripe, stripe);
    co_return makeError(MetaCode::kFoundBug, fmt::format("{} < {} after extend", guard->dynStripe, stripe));
  }
  co_return WriteTicket::start(directRead, guard->confirmedLength.truncateVer);
}

CoTask<void> RcInode::finishWrite(flat::UserInfo userInfo,
                                  WriteTicket ticket,
                                  uint64_t offset,
                                  ssize_t ret,
                                  const BufferFlush *buffer,
                                  bool flushed) {
  auto guard = co_await dynamicAttr.coLock();
  auto pinode = inode.load()->inode;
  // Without a ticket, no local truncate can have run since: the caller holds the IO gate.
  auto version = ticket ? ticket.truncateVer() : guard->confirmedLength.truncateVer;
  std::optional<meta::VersionedLength> end, dropped;
  uint64_t finishedTails = 0;
  if (buffer) {
    // A full buffer in a write's copy loop ends with part of that write, not acknowledged yet.
    if (flushed) {
      end = meta::VersionedLength{buffer->ackedEnd, version};
    } else if (buffer->dropOnFailure) {
      // The kernel's i_size covers the dropped data, so the hole they leave must not read as EOF.
      dropped = meta::VersionedLength{buffer->ackedEnd, version};
    }
    if (flushed || buffer->dropOnFailure) {
      finishedTails = buffer->pendingFinish;
    }
  } else if (ret >= 0) {
    end = meta::VersionedLength{ret ? offset + ret : 0, version};
  }
  // Under the lock, so the write time kept for this inode is its latest. A failed write may have
  // changed data; a zero-byte write did not.
  finishWriteLocked(*guard,
                    userInfo,
                    std::move(ticket),
                    end,
                    dropped,
                    finishedTails,
                    ret != 0 ? std::optional(UtcClock::now()) : std::nullopt);
  (co_await d.dirtyInodes.coLock())->insert(pinode.id);
}

CoTask<void> RcInode::finishTruncateFailure(flat::UserInfo userInfo, bool dataMayHaveChanged, UtcTime truncateTime) {
  auto guard = co_await dynamicAttr.coLock();
  if (guard->finishTruncateFailure(userInfo, dataMayHaveChanged, truncateTime)) {
    (co_await d.dirtyInodes.coLock())->insert(inode.load()->inode.id);
    // Attributes the kernel cached before this write time must not answer later stats.
    notify_inval_inode(inode.load()->inode.id);
  }
}

// A pending inode leaves pendingCommits once its writes are committed, or when they cannot be: the
// error rejects every retry (the inode is gone, or the writer lost access). A forgotten RcInode then
// leaves the inode table. syncMtx orders this after a failed close that marked it pending.
static CoTask<void> dropPending(const std::shared_ptr<RcInode> &pi, bool giveUp) {
  auto id = pi->inode.load()->inode.id;
  {
    auto syncLock = co_await pi->syncMtx.co_scoped_lock();
    auto attrs = co_await pi->dynamicAttr.coSharedLock();
    if (!giveUp && attrs->written != attrs->synced) {
      co_return;
    }
    (co_await d.pendingCommits.coLock())->erase(id);
  }
  auto lock = co_await d.inodesMutex.co_scoped_lock();
  auto it = d.inodes.find(id);
  if (it != d.inodes.end() && it->second == pi && pi->refcount == 0 &&
      !(co_await d.pendingCommits.coLock())->contains(id)) {
    d.inodes.erase(it);
  }
}

CoTask<void> FuseClients::periodicSync(InodeId inodeId) {
  auto pending = (co_await pendingCommits.coLock())->contains(inodeId);
  if (!pending && !config->periodic_sync().enable()) {
    co_return;
  }

  auto pi = co_await inodeOf(inodeId);
  if (!pi) {
    XLOGF(INFO, "Inode {} not found", inodeId);
    if (pending) {
      (co_await pendingCommits.coLock())->erase(inodeId);
    }
    co_return;
  }
  auto piInodeId = pi->inode.load()->inode.id;

  XLOGF_IF(FATAL, inodeId != piInodeId, "want {}, found {}", inodeId, piInodeId);
  XLOGF(DBG, "PeriodSync {}", piInodeId);

  fuse_ctx ctx{};
  {
    auto writer = co_await pi->dynamicAttr.coSharedLock();
    ctx.uid = writer->writer.toUnderType();
    ctx.gid = writer->writerGid.toUnderType();
  }
  ctx = rootUserMapping.map(ctx);
  auto userInfo = UserInfo(Uid(ctx.uid), Gid(ctx.gid), fuseToken);
  if (d.userConfig.readonly(userInfo)) {
    if (pending) {
      XLOGF(ERR, "drop pending commit of {}: writer {} is read-only", inodeId, ctx.uid);
      co_await dropPending(pi, true);
    }
    co_return;
  }

  auto exclusive = false;
  Result<SyncOutcome> res = makeError(StatusCode::kUnknown);
  while (true) {
    InodeIoGate::WriteLock sharedLock;
    InodeIoGate::TruncateLock exclusiveLock;
    if (exclusive) {
      exclusiveLock = co_await pi->ioGate.mutex.co_scoped_lock();
    } else {
      sharedLock = co_await pi->ioGate.mutex.co_scoped_lock_shared();
    }
    // try flush buf first
    if (config->periodic_sync().flush_write_buf() && pi->wbMtx.try_lock()) {
      SCOPE_EXIT { pi->wbMtx.unlock(); };

      auto wb = pi->writeBuf;
      if (wb && wb->len) {
        auto result = co_await flushWriteBuffer(userInfo, pi, *wb, wb->off + wb->len, true);
        if (result.hasError()) {
          XLOGF(WARN, "{} flush buf failed", inodeId);
          co_return;
        }
      }
    }

    res = co_await sync(userInfo, *pi, SyncType::PeriodSync, exclusive);
    if (res.hasError() || !res->needExclusive) {
      break;
    }
    exclusive = true;
  }
  if (res.hasError()) {
    XLOGF(ERR, "period sync {} failed, error {}", inodeId, res.error());
    if (pending && !shouldOwnFailedClose(res.error())) {
      XLOGF(ERR, "drop pending commit of {}: error {} is not retryable", inodeId, res.error());
      co_await dropPending(pi, true);
    }
    co_return;
  }
  if (res->inode) {
    record("periodic_sync", userInfo.uid.toUnderType());
  }
  if (pending) {
    co_await dropPending(pi, false);
  }

  co_return;
}

void AsyncFuse::handleInit(void *userdata, struct fuse_conn_info *conn) {
  (void)userdata;

  XLOGF(INFO, "hf3fs_init()");
  bool parallelDiropsEnabled = configureParallelDirops(*conn, d.enableParallelDirops);
  XLOGF(INFO,
        "FUSE parallel dirops: {} (configured={}, capable={})",
        parallelDiropsEnabled ? "ON" : "OFF",
        d.enableParallelDirops,
        (conn->capable & FUSE_CAP_PARALLEL_DIROPS) != 0);
  d.supportExpireEntry = (conn->capable & FUSE_CAP_EXPIRE_ONLY) != 0;
  XLOGF(INFO,
        "FUSE notify_expire_entry support (FUSE_EXPIRE_ONLY, kernel protocol >= 7.38): {}",
        d.supportExpireEntry.load());
  if (d.enableWritebackCache && (conn->capable & FUSE_CAP_WRITEBACK_CACHE)) {
    conn->want |= FUSE_CAP_WRITEBACK_CACHE;
    XLOGF(INFO, "FUSE writeback cache: ON");
  }
  // Not inside XLOGF: it skips its arguments when the level is disabled.
  const auto splice = configureSplice(*conn, d.config->enable_splice());
  XLOGF(INFO,
        "FUSE splice read: {}, move: {}, write: {}",
        splice & FUSE_CAP_SPLICE_READ ? "ON" : "OFF",
        splice & FUSE_CAP_SPLICE_MOVE ? "ON" : "OFF",
        splice & FUSE_CAP_SPLICE_WRITE ? "ON" : "OFF");
  if (conn->capable & FUSE_CAP_READDIRPLUS) {
    conn->want |= FUSE_CAP_READDIRPLUS;
    if (conn->capable & FUSE_CAP_READDIRPLUS_AUTO) {
      conn->want |= FUSE_CAP_READDIRPLUS_AUTO;
      XLOGF(INFO, "FUSE readdirplus auto: ON");
    } else {
      XLOGF(INFO, "FUSE readdirplus: ON (auto not supported)");
    }
  }

  // atomic_o_trunc tri-state: nullopt keeps libfuse's default (enabled); an explicit
  // true/false forces the capability either way. Only meaningful when the kernel
  // advertises FUSE_CAP_ATOMIC_O_TRUNC in the INIT handshake.
  if (d.enableAtomicOTrunc.has_value()) {
    if (*d.enableAtomicOTrunc) {
      if (conn->capable & FUSE_CAP_ATOMIC_O_TRUNC) {
        conn->want |= FUSE_CAP_ATOMIC_O_TRUNC;
        XLOGF(INFO, "FUSE atomic_o_trunc: ON (forced)");
      } else {
        XLOGF(WARN, "FUSE atomic_o_trunc forced ON but not supported by kernel");
      }
    } else {
      conn->want &= ~FUSE_CAP_ATOMIC_O_TRUNC;
      XLOGF(INFO, "FUSE atomic_o_trunc: OFF (forced)");
    }
  } else {
    XLOGF(INFO, "FUSE atomic_o_trunc: libfuse default ({})", (conn->want & FUSE_CAP_ATOMIC_O_TRUNC) ? "ON" : "OFF");
  }
  // the negotiated outcome gates blob dir support: its replace
  // activation protocol only reads open flags, which requires the kernel to
  // deliver O_TRUNC in FUSE_OPEN
  d.atomicOTruncEnabled = (conn->capable & FUSE_CAP_ATOMIC_O_TRUNC) != 0 && (conn->want & FUSE_CAP_ATOMIC_O_TRUNC) != 0;
  d.writebackCacheEnabled =
      (conn->capable & FUSE_CAP_WRITEBACK_CACHE) != 0 && (conn->want & FUSE_CAP_WRITEBACK_CACHE) != 0;
  d.fuseCapabilitiesNegotiated.store(true, std::memory_order_release);
  d.warnIfBlobDirInactive();

  // Readahead requests are reads too, so they cannot exceed max_buf_size.
  conn->max_readahead = std::min(d.config->io_bufs().max_readahead(), d.config->io_bufs().max_buf_size());
  conn->max_read = d.config->io_bufs().max_buf_size();
  conn->max_write = d.config->io_bufs().max_buf_size();
  // 1us, the precision meta keeps client times in, so that an explicit time copied from a file (cp -p,
  // touch -r) equals its source.
  conn->time_gran = 1000;
}

void AsyncFuse::handleDestroy(void *userdata) {
  (void)userdata;
  stop();
}

void AsyncFuse::stop() {
  std::call_once(stopped_, [&] {
    // Handlers may await notification tasks, so keep the notifier running.
    if (pool_) pool_->stopAndJoin();
    d.stopFuseNotifications();
  });
}

CoTask<void> AsyncFuse::handleForget(fuse_req_t req, fuse_ino_t fino, uint64_t nlookup) {
  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_forget(ino={}, nlookup={}, pid={})", ino, nlookup, fuse_req_ctx(req)->pid);
  record("forget", getRequestContext(req).uid);

  if (ino.isVirt()) {
    // a virtual inode's state (if any) lives in its serving node; ids no
    // node serves, or entries a node never recorded (e.g. the throwaway mv
    // reply symlink), are silently dropped
    if (auto *node = virtNodeOf(ino)) {
      co_await node->forget(ino, nlookup);
    }
  } else {
    co_await remove_entry(ino, nlookup);
  }
  fuse_reply_none(req);
  co_return;
}

CoTask<void> AsyncFuse::handleLookup(fuse_req_t req,
                                     fuse_ino_t fparent,
                                     const std::string name,
                                     std::optional<MetadataRequestObserver::Ticket> ticket) {
  auto *observation = ticket ? &*ticket : nullptr;
  auto parent = real_ino(fparent);

  XLOGF(OP_LOG_LEVEL, "hf3fs_lookup(parent={}, name={}, pid={})", parent, name, fuse_req_ctx(req)->pid);
  record("lookup", getRequestContext(req).uid);

  auto userInfo = d.requestUserInfo(req);

  struct fuse_entry_param e;
  init_entry(&e, d.userConfig.getConfig(userInfo).attr_timeout(), d.userConfig.getConfig(userInfo).entry_timeout());
  if (parent == InodeId::root() && name == virtDir) {  // the mount point of the virtual tree
    auto res = co_await virtTree().root.getattr(InodeId::virt(), userInfo);
    if (res.hasError()) {
      handle_error(req, res, false, observation);
    } else {
      fillVirtEntry(&e, *res);
      observedReplyEntry(req, &e, observation);
    }
    co_return;
  }
  auto disp = co_await dirContentNodeOf(parent);
  if (disp.node) {
    // one dispatch for both layers. content-dispatched hooks pre-credit the
    // kernel's reference (VirtNode.h accounting contract), no add_entry.
    // NOTE the error path deliberately never replies entry-shaped: content
    // lookups must not seed negative dentries.
    auto res = co_await withRequestInfo(req, disp.node->lookup(parent, name, userInfo));
    if (res.hasError()) {
      handle_error(req, res, false, observation);
    } else {
      fillVirtEntry(&e, *res);
      if (observedReplyEntry(req, &e, observation) < 0) {
        // No lookup credit reached the kernel; return the node's pre-credit.
        if (auto *node = virtNodeOf(res->id)) {
          co_await node->forget(res->id, 1);
        }
      }
    }
    co_return;
  }
  if (disp.virtId) {
    // an unassigned virtual id; never leak it to the meta service
    observedReplyError(req, ENOENT, observation);
    co_return;
  }

  auto timestamp = SteadyClock::now();
  auto blobRequestedAt = boottimeNow();
  auto res = co_await withRequestInfo(req, d.metaClient->stat(userInfo, parent, name, false));
  if (res.hasError()) {
    handle_error(req, res, true, observation);
  } else {
    if (res->isBlobDir()) {
      // a stat of a live (nlink > 0) blob dir is a liveness proof - keep its
      // confirmation window warm for free (on-demand liveness), so
      // open/create/commit inside the window skip their own re-stat
      d.blobTable.confirmDir(*res, blobRequestedAt);
    }
    if (res->isSpecial() && !d.kernelChecksPermission) {
      // The kernel opens a FIFO or socket without a FUSE open, so only default_permissions
      // enforces its mode: never hand one to a mount without it.
      observedReplyError(req, EOPNOTSUPP, observation);
      co_return;
    }
    if (res->isSymlink()) {
      e.attr_timeout = d.userConfig.getConfig(userInfo).symlink_timeout();
      e.entry_timeout = d.userConfig.getConfig(userInfo).symlink_timeout();
    }
    co_await add_named_entry(res.value(), &e, timestamp, name);
    if (d.userConfig.getConfig(userInfo).sync_on_stat()) {
      if (d.userConfig.getConfig(userInfo).merge_on_stat()) {
        // flush the write buffer as usual (gated by flush_on_stat inside), but skip the meta sync
        // and merge locally tracked dirty attributes into the stat result instead
        if (!(co_await flushAndSync(req,
                                    linux_ino(res.value().id),
                                    true /* flushOnly */,
                                    SyncType::Lookup,
                                    nullptr,
                                    nullptr,
                                    observation))) {
          co_return;
        }
        if (auto pi = co_await inodeOf(res.value().id); pi) {
          // add_entry filled in the reply length
          uint64_t replyLength = e.attr.st_size;
          if (!(co_await statMergeOrSync(req, SyncType::Lookup, *pi, res.value(), replyLength, observation))) {
            co_return;
          }
          if (res->isFile()) {
            res->asFile().length = replyLength;
          }
          fillLinuxStat(e.attr, res.value());
        }
      } else if (!(co_await flushAndSync(req,
                                         linux_ino(res.value().id),
                                         false /* flushOnly */,
                                         SyncType::Lookup,
                                         nullptr,
                                         &e,
                                         observation))) {
        co_return;
      }
    }
    observedReplyEntry(req, &e, observation);
  }
}

CoTask<void> AsyncFuse::handleGetattr(fuse_req_t req,
                                      fuse_ino_t fino,
                                      std::optional<struct fuse_file_info> fi,
                                      std::optional<MetadataRequestObserver::Ticket> ticket,
                                      std::optional<double> attrTimeout) {
  auto *observation = ticket ? &*ticket : nullptr;
  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_getattr(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("getattr", getRequestContext(req).uid);

  struct ::stat buf;

  auto userInfo = d.requestUserInfo(req);

  if (ino.isVirt()) {
    if (auto *node = virtNodeOf(ino)) {
      auto res = co_await node->getattr(ino, userInfo);
      if (res.hasError()) {
        handle_error(req, res, false, observation);
      } else {
        fillLinuxStat(buf, *res);
        observedReplyAttr(req,
                          &buf,
                          res->attrTimeout.value_or(d.userConfig.getConfig(userInfo).attr_timeout()),
                          observation);
      }
    } else {
      // an unassigned virtual id; never leak it to the meta service
      observedReplyError(req, ENOENT, observation);
    }
    co_return;
  }

  // in merge mode the write buffer is still flushed (gated by flush_on_stat inside flushAndSync),
  // but the meta sync is skipped: local dirty attributes are merged into the stat result below
  auto mergeOnStat = d.userConfig.getConfig(userInfo).merge_on_stat();
  if (d.userConfig.getConfig(userInfo).sync_on_stat() && !(co_await flushAndSync(req,
                                                                                 fino,
                                                                                 mergeOnStat /* flushOnly */,
                                                                                 SyncType::GetAttr,
                                                                                 fi.has_value() ? &fi.value() : nullptr,
                                                                                 nullptr,
                                                                                 observation))) {
    co_return;
  }

  auto issuedAt = SteadyClock::now();
  auto blobRequestedAt = boottimeNow();
  auto res = co_await withRequestInfo(req, d.metaClient->stat(userInfo, ino, std::nullopt, false));
  if (res.hasError()) {
    if (res.error().code() == MetaCode::kNotFound) {
      // Invalidate the positive cache; each session checks liveness at commit.
      d.blobTable.invalidateDir(ino);
      // Meta drops a FIFO or socket with its last link, but a process may still hold it open:
      // the kernel serves its data, not its getattr. Answer from the cached attributes with no
      // links, as a local filesystem does for an open, unlinked file.
      if (auto pi = co_await inodeOf(ino); pi && pi->inode.load()->inode.isSpecial()) {
        auto unlinked = pi->inode.load()->inode;
        unlinked.nlink = 0;
        fillLinuxStat(buf, unlinked);
        observedReplyAttr(req,
                          &buf,
                          attrTimeout.value_or(d.userConfig.getConfig(userInfo).attr_timeout()),
                          observation);
        co_return;
      }
    }
    handle_error(req, res, false, observation);
  } else {
    if (res->isBlobDir()) {
      // a stat of a live (nlink > 0) blob dir is a liveness proof - keep its
      // confirmation window warm for free (on-demand liveness)
      d.blobTable.confirmDir(*res, blobRequestedAt);
    }
    auto pi = co_await inodeOf(ino);
    // Update the local state *before* replying: direct reads must already be bounded by the length the kernel
    // takes from this reply, and the reply carries that bound. The cache keeps the raw stat result.
    uint64_t replyLength = 0;
    if (pi) {
      replyLength = co_await pi->update(*res);
      if (res->isFile() || res->isDirectory() || res->isSpecial()) {
        pi->storeInodeSnapshot(*res, issuedAt);
      }
    }
    d.updateBlobDirAcl(*res, issuedAt);
    if (d.userConfig.getConfig(userInfo).sync_on_stat() && mergeOnStat && pi) {
      // merges the local write time as well
      if (!(co_await statMergeOrSync(req, SyncType::GetAttr, *pi, res.value(), replyLength, observation))) {
        co_return;
      }
    } else if (pi) {
      co_await pi->mergeLocalTimes(res.value(), d.config->time_granularity());
    }
    if (pi && res->isFile()) {
      res->asFile().length = replyLength;
    }
    fillLinuxStat(buf, res.value());
    observedReplyAttr(req, &buf, attrTimeout.value_or(d.userConfig.getConfig(userInfo).attr_timeout()), observation);
  }
}

#ifndef FUSE_READ_ONLY
CoTask<void> AsyncFuse::handleSetattr(fuse_req_t req,
                                      fuse_ino_t fino,
                                      struct stat attr,
                                      int to_set,
                                      std::optional<struct fuse_file_info> fi) {
  (void)fi;

  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_setattr(ino={}, to_set={}, pid={})", ino, to_set, fuse_req_ctx(req)->pid);
  record("setattr", getRequestContext(req).uid);

  // virtual inodes route to the serving node's setattr hook (partial support
  // is the node's business, default EPERM), before any inode-table lookup -
  // their FileHandle::rcinode is null and inodeOf would come up empty anyway
  if (ino.isVirt()) {
    if (auto *node = virtNodeOf(ino)) {
      auto res = co_await withRequestInfo(req, node->setattr(ino, attr, to_set, userInfo));
      if (res.hasError()) {
        handle_error(req, res);
      } else {
        struct ::stat buf;
        fillLinuxStat(buf, *res);
        fuse_reply_attr(req, &buf, res->attrTimeout.value_or(d.userConfig.getConfig(userInfo).attr_timeout()));
      }
    } else {
      fuse_reply_err(req, EPERM);
    }
    co_return;
  }

  struct fuse_file_info fi2 {};
  if (!fi) {
    fi = fi2;
  }
  auto pi = co_await inodeOf(*fi, ino);
  if (!pi) {
    // not materialized (should not happen for a real ino the kernel holds);
    // the SET_ATTR_SIZE path below dereferences pi unconditionally
    fuse_reply_err(req, ENOENT);
    co_return;
  }

  // The kernel installs a SETATTR reply's size unconditionally: a reply from a meta RPC first goes through
  // updateForReply, so direct reads are bounded by at least that size and it covers this mount's acknowledged writes.
  // A truncate's own result is already both.
  std::optional<Result<Inode>> res;
  bool replyUpdated = false;
  if (to_set & (FUSE_SET_ATTR_MODE | FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID)) {
    std::optional<Permission> perm = std::nullopt;
    std::optional<Uid> uid = std::nullopt;
    std::optional<Gid> gid = std::nullopt;
    if (to_set & FUSE_SET_ATTR_UID) {
      uid = Uid(attr.st_uid);
    }
    if (to_set & FUSE_SET_ATTR_GID) {
      gid = Gid(attr.st_gid);
    }
    if (to_set & FUSE_SET_ATTR_MODE) {
      perm = Permission(attr.st_mode & ALLPERMS);
    }
    auto issuedAt = SteadyClock::now();
    res =
        co_await withRequestInfo(req, d.metaClient->setPermission(userInfo, ino, std::nullopt, false, uid, gid, perm));
    if (res->hasError()) {
      handle_error(req, res.value());
      co_return;
    }
    if (res->value().isBlobDir()) {
      // A successful mutation fences all reads issued before its completion,
      // including GETATTRs that started while setPermission was in flight.
      issuedAt = SteadyClock::now();
    }
    if (pi) {
      pi->storeInodeSnapshot(res->value(), issuedAt);
    }
    d.updateBlobDirAcl(res->value(), issuedAt);
    co_await pi->updateForReply(res->value(), d.config->time_granularity());
    replyUpdated = true;
  }
  if (to_set & FUSE_SET_ATTR_SIZE) {
    res = co_await withRequestInfo(req, truncate(userInfo, pi, attr.st_size));
    if (res->hasError()) {
      handle_error(req, res.value());
      co_return;
    }
    replyUpdated = false;
  }
  if (to_set & (FUSE_SET_ATTR_ATIME | FUSE_SET_ATTR_MTIME)) {
    std::optional<UtcTime> atime, mtime;
    if (to_set & FUSE_SET_ATTR_ATIME) {
      pi->readAtime.resetRead();
      atime = (to_set & FUSE_SET_ATTR_ATIME_NOW) ? SETATTR_TIME_NOW : explicitTime(attr.st_atim);
    }
    if (to_set & FUSE_SET_ATTR_MTIME) {
      mtime = (to_set & FUSE_SET_ATTR_MTIME_NOW) ? SETATTR_TIME_NOW : explicitTime(attr.st_mtim);
    }
    // A utimens that sets mtime stands for the writes this mount completed before it: flush the
    // buffered ones, keep commits out until utimes returns, and on success commit them without another mtime event.
    InodeIoGate::WriteLock ioLock;
    std::unique_lock<folly::coro::Mutex> syncLock;
    uint64_t absorbedUpTo = 0;
    auto absorb = mtime.has_value() && pi->inode.load()->inode.isFile();
    if (absorb) {
      ioLock = co_await pi->ioGate.mutex.co_scoped_lock_shared();
      auto flushed = co_await withRequestInfo(req, flushWriteBuf(userInfo, pi));
      if (flushed.hasError()) {
        handle_error(req, flushed);
        co_return;
      }
      syncLock = co_await pi->syncMtx.co_scoped_lock();
      auto attrs = co_await pi->dynamicAttr.coSharedLock();
      absorbedUpTo = attrs->written;
    }
    // Sample this event independently of explicit atime/mtime targets. UTIME_NOW stays the sentinel;
    // meta decides whether to use the client's local clock for this event.
    auto clientTime = UtcClock::now();
    auto issuedAt = SteadyClock::now();
    res = co_await withRequestInfo(req,
                                   d.metaClient->utimes(userInfo, ino, std::nullopt, false, atime, mtime, clientTime));
    if (res->hasError()) {
      handle_error(req, res.value());
      co_return;
    }
    if (pi) {
      pi->storeInodeSnapshot(res->value(), issuedAt);
    }
    d.updateBlobDirAcl(res->value(), issuedAt);
    // Still holding the IO gate and syncMtx of an absorbing utimens.
    co_await pi->updateForReply(res->value(),
                                d.config->time_granularity(),
                                absorb ? std::optional(absorbedUpTo) : std::nullopt);
    replyUpdated = true;
  }

  // The kernel installs a SETATTR reply without checking attr_version, possibly after a commit that
  // this reply predates invalidated the cache, so it must expire at once.
  if (res) {
    struct ::stat buf;
    if (!replyUpdated) {
      co_await pi->mergeLocalTimes(res->value(), d.config->time_granularity());
    }
    fillLinuxStat(buf, res->value());
    fuse_reply_attr(req, &buf, 0);
  } else {
    co_await handleGetattr(req, linux_ino(ino), fi, std::nullopt, 0);
  }
}
#endif

CoTask<void> AsyncFuse::handleReadlink(fuse_req_t req, fuse_ino_t fino) {
  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_readlink(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("readlink", getRequestContext(req).uid);

  auto userInfo = d.requestUserInfo(req);

  if (ino.isVirt()) {
    if (auto *node = virtNodeOf(ino)) {
      auto res = co_await node->getattr(ino, userInfo);  // the target rides in VirtAttrs
      if (res.hasError()) {
        handle_error(req, res);
      } else if (res->isSymlink()) {
        fuse_reply_readlink(req, res->target.c_str());
      } else {
        fuse_reply_err(req, EINVAL);
      }
    } else {
      // an unassigned virtual id; never leak it to the meta service
      fuse_reply_err(req, ENOENT);
    }
    co_return;
  }
  fuse_file_info fi{};
  auto ptr = co_await inodeOf(fi, ino);
  if (!ptr) {
    XLOGF(ERR, "Inode {} not found", ino);
    fuse_reply_err(req, ENOENT);
    co_return;
  }
  auto inode = ptr->inode.load()->inode;
  if (inode.isSymlink()) {
    fuse_reply_readlink(req, inode.asSymlink().target.c_str());
  } else {
    fuse_reply_err(req, EINVAL);
  }
}

#ifndef FUSE_READ_ONLY
CoTask<void> AsyncFuse::handleMknod(fuse_req_t req,
                                    fuse_ino_t fparent,
                                    const std::string name,
                                    mode_t mode,
                                    dev_t rdev) {
  (void)rdev;

  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto parent = real_ino(fparent);

  XLOGF(OP_LOG_LEVEL, "hf3fs_mknod(parent={}, name={}, mode={}, pid={})", parent, name, mode, fuse_req_ctx(req)->pid);
  record("mknod", getRequestContext(req).uid);

  // 3FS holds no device inodes, and FIFOs and sockets only with enable_special_files on a
  // default_permissions mount: the kernel opens them without asking the daemon, so only its
  // own permission check enforces their mode. mknod(2) reports a node type the filesystem
  // cannot hold as EPERM, and callers such as overlay whiteouts fall back on exactly that;
  // ENOSYS would claim the call itself is missing.
  auto special = std::optional<meta::Special::Kind>();
  if (S_ISFIFO(mode)) {
    special = meta::Special::Kind::Fifo;
  } else if (S_ISSOCK(mode)) {
    special = meta::Special::Kind::Socket;
  }
  if (!S_ISREG(mode) && !(special && d.config->enable_special_files() && d.kernelChecksPermission)) {
    fuse_reply_err(req, EPERM);
    co_return;
  }

  auto disp = co_await dirContentNodeOf(parent);
  if (disp.node || disp.virtId) {  // no mknod under virtual or content-claimed dirs
    fuse_reply_err(req, EPERM);
    co_return;
  }

  auto timestamp = SteadyClock::now();
  if (special) {
    auto res = co_await withRequestInfo(
        req,
        d.metaClient->mknod(userInfo, parent, Path(name), meta::Permission(mode & ALLPERMS), *special));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      struct fuse_entry_param e;
      init_entry(&e, d.userConfig.getConfig(userInfo).attr_timeout(), d.userConfig.getConfig(userInfo).entry_timeout());
      co_await add_entry(*res, &e, timestamp);
      fuse_reply_entry(req, &e);
    }
    co_return;
  }

  auto res = co_await withRequestInfo(
      req,
      d.metaClient->createV2(userInfo, parent, name, meta::Permission(mode & ALLPERMS), O_RDONLY, UtcClock::now()));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    // Without O_EXCL the reply may be an existing inode, installed by the kernel unchecked.
    struct fuse_entry_param e;
    init_entry(&e, 0, d.userConfig.getConfig(userInfo).entry_timeout());
    co_await add_named_entry(res->inode, &e, timestamp, name);
    fuse_reply_entry(req, &e);
  }
}

CoTask<void> AsyncFuse::handleMkdir(fuse_req_t req, fuse_ino_t fparent, const std::string name, mode_t mode) {
  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto parent = real_ino(fparent);

  XLOGF(OP_LOG_LEVEL, "hf3fs_mkdir(parent={}, name={}, mode={}, pid={})", parent, name, mode, fuse_req_ctx(req)->pid);
  record("mkdir", getRequestContext(req).uid);

  auto disp = co_await dirContentNodeOf(parent);
  if (disp.node || disp.virtId) {  // no mkdir under virtual or content-claimed dirs
    fuse_reply_err(req, EPERM);
    co_return;
  }

  auto timestamp = SteadyClock::now();
  auto res =
      co_await withRequestInfo(req,
                               d.metaClient->mkdirs(userInfo, parent, name, meta::Permission(mode & ALLPERMS), false));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    struct fuse_entry_param e;
    init_entry(&e, d.userConfig.getConfig(userInfo).attr_timeout(), d.userConfig.getConfig(userInfo).entry_timeout());
    co_await add_entry(res.value(), &e, timestamp);
    fuse_reply_entry(req, &e);
  }
}
#endif

CoTask<void> AsyncFuse::handleUnlink(fuse_req_t req, fuse_ino_t fparent, const std::string name) {
  auto userInfo = d.requestUserInfo(req);

  auto parent = real_ino(fparent);

  XLOGF(OP_LOG_LEVEL, "hf3fs_unlink(parent={}, name={}, pid={})", parent, name, fuse_req_ctx(req)->pid);
  record("unlink", getRequestContext(req).uid);

  // one dispatch for both layers, ahead of the readonly checks below: node
  // unlink semantics are the node's business (iovs unlink stays available on
  // readonly mounts as before; the blob node enforces readonly itself)
  auto disp = co_await dirContentNodeOf(parent);
  if (disp.node) {
    auto res = co_await withRequestInfo(req, disp.node->unlink(parent, name, userInfo));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      fuse_reply_err(req, 0);
    }
    co_return;
  }
  if (disp.virtId) {
    // an unassigned virtual id; never leak it to the meta service
    fuse_reply_err(req, EPERM);
    co_return;
  }

#ifdef FUSE_READ_ONLY
  // In read-only build, only iovs virtual directory unlink is allowed.
  fuse_reply_err(req, EROFS);
  co_return;
#else
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto res = co_await withRequestInfo(req, d.metaClient->unlink(userInfo, parent, name));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    fuse_reply_err(req, 0);
  }
#endif
}

#ifndef FUSE_READ_ONLY
CoTask<void> AsyncFuse::handleRmdir(fuse_req_t req, fuse_ino_t fparent, const std::string name) {
  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto parent = real_ino(fparent);

  XLOGF(OP_LOG_LEVEL, "hf3fs_rmdir(parent={}, name={}, pid={})", parent, name, fuse_req_ctx(req)->pid);
  record("rmdir", getRequestContext(req).uid);

  if (parent.isVirt()) {  // no rmdir under virtual dirs
    fuse_reply_err(req, EPERM);
    co_return;
  }

  // Meta checks blob emptiness after resolving the inode. No child stat or
  // storage precheck here: ordinary rmdir keeps its single metadata request.
  auto res = co_await withRequestInfo(req, d.metaClient->rmdir(userInfo, parent, name, false));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    fuse_reply_err(req, 0);
  }
}
#endif

CoTask<void> AsyncFuse::handleSymlink(fuse_req_t req,
                                      const std::string link,
                                      fuse_ino_t fparent,
                                      const std::string name) {
  auto userInfo = d.requestUserInfo(req);

  auto parent = real_ino(fparent);
  auto pid = proc_tgid(fuse_req_ctx(req)->pid);

  XLOGF(OP_LOG_LEVEL, "hf3fs_symlink(link={}, parent={}, name={}, pid={})", link, parent, name, pid);
  record("symlink", getRequestContext(req).uid);

  static const auto mountPoint = d.fuseMountpoint.lexically_normal();
  static const auto remountPref =
      d.fuseRemountPref ? std::make_optional(d.fuseRemountPref->lexically_normal()) : std::nullopt;

  struct fuse_entry_param e;
  init_entry(&e,
             d.userConfig.getConfig(userInfo).symlink_timeout(),
             d.userConfig.getConfig(userInfo).symlink_timeout());

  // one dispatch for both layers, ahead of the readonly checks below: node
  // symlink semantics are the node's business (iovs/set-conf stay available
  // on readonly mounts as before; content-claimed dirs take no symlinks -
  // their nodes keep the default kNoPermission)
  auto disp = co_await dirContentNodeOf(parent);
  if (disp.node) {
    VirtCaller caller{.tgid = pid, .tid = fuse_req_ctx(req)->pid, .uid = fuse_req_ctx(req)->uid};
    auto res = co_await withRequestInfo(req, disp.node->symlink(parent, link, name, userInfo, caller));
    if (res.hasError()) {
      handle_error(req, res);
      co_return;
    }
    fillVirtEntry(&e, *res);
    fuse_reply_entry(req, &e);
    if (disp.node->isRmRf()) {
      // one-shot command entry: tell the kernel to drop the dentry it just
      // created, asynchronously so it can't race the reply above
      d.notifier.add([parent, name = std::string(name)]() { notify_inval_entry(parent, name); });
    }
    co_return;
  }
  if (disp.virtId) {
    // an unassigned virtual id; never leak it to the meta service
    fuse_reply_err(req, EPERM);
    co_return;
  }

#ifdef FUSE_READ_ONLY
  // In read-only build, only virtual directory operations (iovs, set-conf)
  // are allowed through symlink. Real symlink/mv/rm operations are blocked.
  fuse_reply_err(req, EROFS);
  co_return;
#else
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  static const std::string mvPref = "mv:";
  if (!strncmp(link.c_str(), mvPref.c_str(), mvPref.size())) {
    auto rlink = link.c_str() + mvPref.size();
    auto res = co_await withRequestInfo(req, extractServerDirPath(rlink, userInfo));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      auto res2 = co_await withRequestInfo(req, [this, &userInfo, &res, parent, name]() -> CoTryTask<Inode> {
        co_return co_await d.metaClient->rename(userInfo, res->inode.id, res->name, parent, name);
      }());

      if (res2.hasError()) {
        handle_error(req, res2);
      } else {
        auto viid = InodeId::rmRfTemporary(res->inode.id);
        fillVirtEntry(&e, makeVirtSymlink(viid, rlink, 0777));

        d.notifier.add([res, viid, parent, name = std::string(name), req, e]() {
          if (res->inode.id != parent) {
            notify_inval_entry(res->inode.id, res->name);
            fuse_reply_entry(req, &e);
          } else {
            fuse_reply_entry(req, &e);
            notify_inval_entry(res->inode.id, res->name);
          }
          notify_inval_entry(parent, name);
          notify_inval_inode(viid);
        });
      }
    }

    co_return;
  }

  auto timestamp = SteadyClock::now();
  auto res = co_await withRequestInfo(req, d.metaClient->symlink(userInfo, parent, name, link));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    co_await add_entry(res.value(), &e, timestamp);
    fuse_reply_entry(req, &e);
  }
#endif
}

#ifndef FUSE_READ_ONLY
CoTask<void> AsyncFuse::handleRename(fuse_req_t req,
                                     fuse_ino_t fparent,
                                     const std::string name,
                                     fuse_ino_t fnewparent,
                                     const std::string newname,
                                     unsigned int flags) {
  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto parent = real_ino(fparent);
  auto newparent = real_ino(fnewparent);

  XLOGF(OP_LOG_LEVEL,
        "hf3fs_rename(parent={}, name={}, newparent={}, newname={}, flags={}, pid={})",
        parent,
        name,
        newparent,
        newname,
        flags,
        fuse_req_ctx(req)->pid);
  record("rename", getRequestContext(req).uid);

  // ENOSYS makes Linux permanently disable FUSE_RENAME2 on this connection.
  // Reject only this request, so unsupported flags and hot configuration changes
  // do not disable subsequent supported operations.
  if ((flags != 0 && flags != RENAME_EXCHANGE && flags != RENAME_NOREPLACE) ||
      (flags != 0 && !d.config->enable_renameat2())) {
    fuse_reply_err(req, EINVAL);
    co_return;
  }

  auto src = co_await dirContentNodeOf(parent);
  if (src.node || src.virtId) {  // no renaming out of virtual or content-claimed dirs
    fuse_reply_err(req, flags ? EINVAL : EPERM);
    co_return;
  }

  auto dst = co_await dirContentNodeOf(newparent);
  if (dst.node) {
    // Virtual command nodes cannot implement atomic exchange/no-replace.
    // In particular, never interpret a flagged rename as recursive removal.
    if (flags != 0) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    // rename-into semantics are the node's business (rm-rf's command entry;
    // content-claimed dirs keep the default kNoPermission)
    auto res = co_await withRequestInfo(req, dst.node->renameInto(parent, name, newname, userInfo));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      fuse_reply_err(req, 0);  // ENOENT);
      if (dst.node->isRmRf()) {
        // the entry the kernel thinks was just renamed in is not real; after
        // the reply its d_move leaves the dentry (newparent, newname), so
        // that's the name to drop
        d.notifier.add([newparent, newname = std::string(newname)]() { notify_inval_entry(newparent, newname); });
      }
    }
    co_return;
  }
  if (dst.virtId) {
    // an unassigned virtual id; never leak it to the meta service
    fuse_reply_err(req, flags ? EINVAL : EPERM);
    co_return;
  }

  auto res = co_await withRequestInfo(
      req,
      d.metaClient->rename(userInfo, parent, name, newparent, newname, false /* moveToTrash */, flags));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    // The renamed inode now carries newname. With RENAME_EXCHANGE the other inode keeps
    // its previous selection until its next lookup.
    if (res->isFile() && d.config->sessionless_write().enable()) {
      if (auto renamed = co_await inodeOf(res->id)) {
        renamed->sessionlessName.store(isSessionlessName(newname), std::memory_order_relaxed);
      }
    }
    fuse_reply_err(req, 0);
  }
}

CoTask<void> AsyncFuse::handleLink(fuse_req_t req, fuse_ino_t fino, fuse_ino_t fnewparent, const std::string newname) {
  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto ino = real_ino(fino);
  auto newparent = real_ino(fnewparent);

  XLOGF(OP_LOG_LEVEL,
        "hf3fs_link(ino={}, newparent={}, newname={}, pid={})",
        ino,
        newparent,
        newname,
        fuse_req_ctx(req)->pid);
  record("link", getRequestContext(req).uid);

  if (ino.isVirt()) {
    // hardlinking a virtual dir reports EISDIR like a real dir; anything
    // else virtual (iov/conf symlinks) is simply not linkable
    bool isDir = false;
    if (auto *node = virtNodeOf(ino)) {
      auto res = co_await node->getattr(ino, userInfo);
      isDir = !res.hasError() && res->isDirectory();
    }
    fuse_reply_err(req, isDir ? EISDIR : EPERM);
    co_return;
  }

  auto dst = co_await dirContentNodeOf(newparent);
  if (dst.node || dst.virtId) {  // no linking into virtual or content-claimed dirs
    fuse_reply_err(req, EPERM);
    co_return;
  }

  auto timestamp = SteadyClock::now();
  auto res =
      co_await withRequestInfo(req,
                               d.metaClient->hardLink(userInfo, ino, std::nullopt, newparent, Path(newname), false));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    // An existing inode, installed by the kernel without checking attr_version.
    struct fuse_entry_param e;
    init_entry(&e, 0, d.userConfig.getConfig(userInfo).entry_timeout());
    co_await add_named_entry(res.value(), &e, timestamp, newname);
    fuse_reply_entry(req, &e);
  }
}
#endif

bool AsyncFuse::tryHandleOpen(fuse_req_t req, fuse_ino_t fino, struct fuse_file_info &fi) {
  const auto ino = real_ino(fino);
  if (ino.isVirt() || fi.fh || (fi.flags & (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND))) {
    return false;
  }
  std::shared_ptr<RcInode> inode;
  {
    std::shared_lock lock(d.inodesMutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    auto it = d.inodes.find(ino);
    if (it == d.inodes.end() || !it->second) return false;
    inode = it->second;
  }

  XLOGF(OP_LOG_LEVEL, "hf3fs_open(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("open", getRequestContext(req).uid);
  prepareFileOpen(d.requestUserInfo(req), std::move(inode), fi);
  if (fuse_reply_open(req, &fi) < 0) {
    delete reinterpret_cast<FileHandle *>(fi.fh);
  }
  return true;
}

CoTask<void> AsyncFuse::handlePoll(fuse_req_t req,
                                   fuse_ino_t fino,
                                   std::optional<struct fuse_file_info> fi,
                                   std::shared_ptr<fuse_pollhandle> ph) {
  auto ino = real_ino(fino);
  if (replyDefaultPoll(req, ino)) co_return;
  XLOGF(OP_LOG_LEVEL, "hf3fs_poll(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  auto *node = virtNodeOf(ino);
  auto *fh = fi && fi->fh ? reinterpret_cast<FileHandle *>(fi->fh) : nullptr;
  if (!node || !fh || !fh->virt) {
    fuse_reply_err(req, EBADF);
    co_return;
  }
  std::function<int()> notify;
  if (ph) {
    if (!d.pollSession) {
      fuse_reply_err(req, EIO);
      co_return;
    }
    notify = d.pollSession->subscribe([ph = std::move(ph)] {
      auto result = fuse_lowlevel_notify_poll(ph.get());
      if (result < 0) XLOGF_EVERY_MS(ERR, 1000, "failed to notify IOR poll waiter: {}", result);
      return result;
    });
  }
  auto res = co_await node->poll(*fh->virt, std::move(notify));
  if (res.hasError())
    handle_error(req, res);
  else
    fuse_reply_poll(req, *res);
}

CoTask<void> AsyncFuse::handleOpen(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi) {
  auto userInfo = d.requestUserInfo(req);
  auto ino = real_ino(fino);

  if ((fi->flags & O_WRONLY) || (fi->flags & O_RDWR) || (fi->flags & O_CREAT) || (fi->flags & O_EXCL) ||
      (fi->flags & O_TRUNC) || (fi->flags & O_APPEND)) {
    if (ino != InodeId::metaJson() && d.userConfig.readonly(userInfo)) {
      fuse_reply_err(req, EROFS);
      co_return;
    }
  }

  XLOGF(OP_LOG_LEVEL, "hf3fs_open(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("open", getRequestContext(req).uid);

  // virtual files route to the serving node's open hook; the node
  // decides the fi flags, the handler just carries them and the handle
  if (ino.isVirt()) {
    auto *node = virtNodeOf(ino);
    if (!node) {
      fuse_reply_err(req, ENOENT);
      co_return;
    }
    auto res = co_await withRequestInfo(req, node->open(ino, fi->flags, userInfo));
    if (res.hasError()) {
      handle_error(req, res);
      co_return;
    }
    auto handle = std::move(*res);
    fi->direct_io = handle->directIo;
    fi->keep_cache = handle->keepCache;
    fi->parallel_direct_writes = handle->parallelDirectWrites;
    fi->fh = (uintptr_t)(new FileHandle{nullptr, (bool)(fi->flags & O_DIRECT), nullptr, std::move(handle)});
    if (fuse_reply_open(req, &fi.value()) < 0) {
      // No kernel RELEASE follows an undelivered open reply.
      auto *fh = (FileHandle *)fi->fh;
      co_await node->release(ino, *fh->virt);
      delete fh;
    }
    co_return;
  }

  auto ptr = co_await inodeOf(*fi, ino);

  if (!ptr) {
    XLOGF(ERR, "hf3fs_open(ino={}): inode not found in list.", ino);
    fuse_reply_err(req, ENOENT);
    co_return;
  }

  std::unique_ptr<meta::client::WriteLease> lease;
  if ((fi->flags & O_ACCMODE) == O_WRONLY || (fi->flags & O_ACCMODE) == O_RDWR) {
    auto res = co_await withRequestInfo(req, d.metaClient->openV2(userInfo, ino, fi->flags, sessionlessWrite(*ptr)));
    if (res.hasError()) {
      handle_error(req, res);
      co_return;
    }
    lease = std::move(res->lease);
    if (res->needTruncate) {
      auto truncated = co_await withRequestInfo(req, truncate(userInfo, ptr, 0, &*res));
      if (truncated.hasError()) {
        co_await closeUngated(userInfo, *ptr, std::move(lease));
        handle_error(req, truncated);
        co_return;
      }
    }
  }

  prepareFileOpen(userInfo, ptr, *fi, std::move(lease));
  if (fuse_reply_open(req, &fi.value()) < 0) {
    auto *fh = (FileHandle *)fi->fh;
    if (fh->writeLease) co_await closeUngated(userInfo, *ptr, std::move(fh->writeLease));
    delete fh;
  }
}

CoTask<void> AsyncFuse::handleRead(fuse_req_t req,
                                   fuse_ino_t fino,
                                   size_t size,
                                   off_t off,
                                   std::optional<struct fuse_file_info> fi) {
  auto ino = real_ino(fino);
  static auto mountName = d.fuseRemountPref.value_or(d.fuseMountpoint).native();
  static monitor::CountRecorder zerofillBytes("fuse.read.hole_zerofill_bytes",
                                              monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder readLatency("fuse.read.latency",
                                              monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder readDist("fuse.read.size",
                                                monitor::TagSet{{monitor::TagKey::kMountName, mountName}});

  auto uids = std::to_string(getRequestContext(req).uid);
  auto start = SteadyClock::now();

  XLOGF(OP_LOG_LEVEL, "hf3fs_read(ino={}, size={}, off={}, pid={})", ino, size, off, fuse_req_ctx(req)->pid);
  record("read", getRequestContext(req).uid);

  // virtual files: route to the serving node's read hook through the open
  // handle. the data lands straight in a leased registered buffer, replied
  // and returned
  if (ino.isVirt()) {
    auto *fh = fi && fi->fh ? (FileHandle *)fi->fh : nullptr;
    auto *node = virtNodeOf(ino);
    if (!node || !fh || !fh->virt) {
      fuse_reply_err(req, EBADF);
      co_return;
    }
    auto rdmabuf = co_await d.bufPool->allocate();
    if (!rdmabuf) {
      XLOGF(CRITICAL, "Failed to allocate RDMA buffer");
      handle_error(req, Result<Void>(makeError(StatusCode::kNotEnoughMemory)));
      co_return;
    }
    auto memh = IOBuffer(rdmabuf);
    auto res = co_await withRequestInfo(req, node->read(*fh->virt, off, (uint8_t *)memh.data(), size, &memh));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      fuse_reply_buf(req, (char *)memh.data(), *res);
    }
    co_return;
  }

  auto userInfo = d.requestUserInfo(req);
  readDist.addSample(size, monitor::TagSet{{monitor::TagKey::kUid, uids}});

  auto pi = co_await inodeOf(*fi, ino);

  bool needsFlush = false;
  if (d.config->io_bufs().write_buf_size()) {
    auto lock = co_await pi->wbMtx.co_scoped_lock();
    needsFlush = pi->writeBuf && pi->writeBuf->len;
  }
  if (needsFlush) {
    if (d.userConfig.readonly(userInfo)) {
      fuse_reply_err(req, EROFS);
      co_return;
    }
    // Flushing writes needs the gate; storage reads do not. Recheck the buffer
    // after acquiring locks in gate -> buffer order, since another task may flush it.
    auto ioLock = co_await pi->ioGate.mutex.co_scoped_lock_shared();
    auto lock = co_await pi->wbMtx.co_scoped_lock();
    auto wb = pi->writeBuf;
    if (wb && wb->len) {
      XLOGF(DBG, "flushing for read");
      if (!co_await flushWriteBuffer(req, pi, *wb, wb->off + wb->len)) {
        co_return;
      }
    }
  }

  std::optional<IOBuffer> memh;
  // Replies the error and returns false if no buffer could be allocated.
  auto allocateBuffer = [&]() -> CoTask<bool> {
    auto rdmabuf = co_await d.bufPool->allocate();
    if (!rdmabuf) {
      XLOGF(CRITICAL, "Failed to allocate RDMA buffer");
      handle_error(req, Result<Void>(makeError(StatusCode::kNotEnoughMemory)));
      co_return false;
    }
    memh.emplace(rdmabuf);
    if (d.memsetBeforeRead) {
      memset(memh->data(), 0, size);
    }
    co_return true;
  };
  if (!co_await allocateBuffer()) co_return;

  auto &config = d.userConfig.getConfig(userInfo);
  if (config.dryrun_bench_mode()) {
    fuse_reply_buf(req, (char *)memh->data(), size);
    co_return;
  }

  std::vector<ssize_t> res(1);
  // Read [off, off + size) from storage into memh, holes inside the data zero-filled, following layout changes.
  // Replies the error and returns false if the read cannot be issued; storage errors are left in res.
  auto readStorage = [&]() -> CoTask<bool> {
    while (true) {
      std::vector<bool> hasChunkNotFound(1);
      auto inodeT = pi->inode.load();
      auto &inode = inodeT->inode;
      auto inodeTime = inodeT->inodeUpdateTime;
      PioV ioExec(*d.storageClient, config.chunk_size_limit(), res, &hasChunkNotFound);
      res[0] = 0;
      auto retAdd = ioExec.addRead(0, inode, off, size, memh->data(), *memh);
      if (retAdd.hasError()) {
        handle_error(req, retAdd);
        co_return false;
      }

      auto retExec = co_await withRequestInfo(req, ioExec.executeRead(userInfo, d.config->storage_io().read()));
      if (retExec.hasError()) {
        handle_error(req, retExec);
        co_return false;
      }

      ioExec.finishIo(true);

      auto layoutTimeout = d.config->migration_layout_timeout();
      if (hasChunkNotFound[0] && layoutTimeout && SteadyClock::now() - inodeTime > *layoutTimeout) {
        auto timestamp = SteadyClock::now();
        auto rr = co_await withRequestInfo(req, d.metaClient->stat(userInfo, inode.id, std::nullopt, false));
        if (rr.hasError()) {
          handle_error(req, rr, true);
          co_return false;
        } else {
          pi->storeInodeSnapshot(rr.value(), timestamp);
          if (rr.value().asFile().layout == inode.asFile().layout) {
            co_return true;
          }
        }
      } else {
        co_return true;
      }
    }
  };
  auto zeroFill = [&](uint64_t end) {
    auto dataEnd = (uint64_t)off + (uint64_t)res[0];
    if (dataEnd < end) {
      memset((char *)memh->data() + res[0], 0, end - dataEnd);
      zerofillBytes.addSample(end - dataEnd, monitor::TagSet{{monitor::TagKey::kUid, uids}});
    }
    res[0] = end - off;
  };

  // A short read cannot tell EOF from a hole: missing chunks, or unwritten tails of chunks.
  // FUSE_READ carries the file's current flags, which F_SETFL may change after open.
  auto *fh = (FileHandle *)fi->fh;
  auto direct = (fi->flags & O_DIRECT) || !fh || fh->fopenDirectIo;
  if (!config.read_hole_zerofill()) {
    if (!co_await readStorage()) co_return;
  } else if (!direct) {
    // A page cache fill: reply all of it, holes and tail zeroed. The kernel never shows the user bytes beyond its
    // i_size, while a short reply would shrink i_size (spurious EOF and SIGBUS) even below a hole.
    if (!co_await readStorage()) co_return;
    if (res[0] >= 0) {
      zeroFill(off + size);
    }
  } else {
    // A direct read is replied up to the length sampled before storage (DirectReadState). Holes below it read as
    // zeros, while data beyond it is only replied when no local write may have put it there.
    for (auto slow = false;; slow = true) {
      // Overlapped this mount's truncate: read again with the truncate kept out.
      InodeIoGate::WriteLock ioLock;
      if (slow) {
        // Writes allocate their buffers holding the gate, so a buffer must not be held while waiting for it.
        memh.reset();
        ioLock = co_await pi->ioGate.mutex.co_scoped_lock_shared();
        if (!co_await allocateBuffer()) co_return;
      }
      auto before = pi->directRead.sample();
      if (!slow && (before.truncateSeq & 1)) {
        continue;
      }
      if (!co_await readStorage()) co_return;
      auto startedAfter = pi->directRead.writesStarted.load(std::memory_order_acquire);
      if (!slow && pi->directRead.truncateSeq.load(std::memory_order_acquire) != before.truncateSeq) {
        continue;
      }
      if (res[0] >= 0) {
        zeroFill(directReadEnd(off, size, off + res[0], before, startedAfter));
      }
      break;
    }
  }

  readLatency.addSample(SteadyClock::now() - start, monitor::TagSet{{monitor::TagKey::kUid, uids}});

  if (res[0] < 0) {
    XLOGF(ERR, "  hf3fs_read error, ino {}, size {}, off {}, err {}", ino, size, off, res[0]);
    fuse_reply_err(req, StatusCode::toErrno(-res[0]));
  } else {
    if (res[0] > 0) {
      if (auto claim = pi->recordReadAndTryReportAtime(res[0], *d.config, UtcClock::now())) {
        if (!d.metaClient->reportAtime(ino)) pi->readAtime.cancelReport(*claim);
      }
    }
    XLOGF(OP_LOG_LEVEL, "  read bytes, {}", res[0]);
    fuse_reply_buf(req, (char *)memh->data(), res[0]);
  }
}

// A registered buffer holding the payload at its start: a large payload's own, else a shared pool buffer it is copied
// into.
static CoTask<Result<IOBuffer>> registeredPayload(const WritePayload &payload) {
  if (const auto *registered = payload.registered()) {
    co_return IOBuffer(*registered);
  }
  auto rdmabuf = co_await d.bufPool->allocate();
  if (!rdmabuf) {
    co_return makeError(StatusCode::kNotEnoughMemory, "cannot allocate a registered buffer for the write payload");
  }
  IOBuffer memh(rdmabuf);
  memcpy(memh.data(), payload.data(), payload.size());
  co_return memh;
}

CoTask<void> AsyncFuse::handleWrite(fuse_req_t req,
                                    fuse_ino_t fino,
                                    WritePayload buffer,
                                    off_t off,
                                    std::optional<struct fuse_file_info> fi) {
  const char *buf = buffer.data();
  size_t size = buffer.size();
  static auto mountName = d.fuseRemountPref.value_or(d.fuseMountpoint).native();
  static monitor::LatencyRecorder writeLatency("fuse.write.latency",
                                               monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder writeDist("fuse.write.size",
                                                 monitor::TagSet{{monitor::TagKey::kMountName, mountName}});

  auto uid = getRequestContext(req).uid;
  auto uids = std::to_string(uid);

  auto start = SteadyClock::now();

  auto userInfo = d.requestUserInfo(req);
  auto ino = real_ino(fino);
  if (ino != InodeId::metaJson() && d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }
  if (ino != InodeId::metaJson() && d.userConfig.getConfig(userInfo).dryrun_bench_mode()) {
    fuse_reply_write(req, size);
    co_return;
  }

  writeDist.addSample(size, monitor::TagSet{{monitor::TagKey::kUid, uids}});

  XLOGF(OP_LOG_LEVEL,
        "hf3fs_write(ino={}, buf={}, size={}, off={}, pid={})",
        ino,
        (uintptr_t)buf,
        size,
        off,
        fuse_req_ctx(req)->pid);
  record("write", getRequestContext(req).uid);

  // virtual files: copy the kernel's data into a leased registered buffer and
  // hand it to the serving node's write hook, along with the request's
  // lock_owner (the provenance the blob commit protocol keys on)
  if (ino.isVirt()) {
    auto *fh = fi && fi->fh ? (FileHandle *)fi->fh : nullptr;
    auto *node = virtNodeOf(ino);
    if (!node || !fh || !fh->virt) {
      fuse_reply_err(req, EBADF);
      co_return;
    }
    auto memh = co_await registeredPayload(buffer);
    if (!memh) {
      XLOGF(CRITICAL, "Failed to allocate RDMA buffer: {}", memh.error());
      handle_error(req, memh);
      co_return;
    }
    auto res = co_await withRequestInfo(
        req,
        node->write(*fh->virt, off, (const uint8_t *)memh->data(), size, &*memh, fi->lock_owner));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      writeLatency.addSample(SteadyClock::now() - start, monitor::TagSet{{monitor::TagKey::kUid, uids}});
      fuse_reply_write(req, *res);
    }
    co_return;
  }

  auto odir = ((FileHandle *)fi->fh)->oDirect;
  auto pi = co_await inodeOf(*fi, ino);

  auto ioLock = co_await pi->ioGate.mutex.co_scoped_lock_shared();
  const auto writeBufSize = d.config->io_bufs().write_buf_size();
  std::unique_lock<folly::coro::Mutex> lock;
  std::shared_ptr<InodeWriteBuf> wb;
  if (writeBufSize) {
    lock = co_await pi->wbMtx.co_scoped_lock();
    wb = pi->writeBuf;
  }
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }
  if (odir || !writeBufSize) {
    if (!wb) {
      if (lock.owns_lock()) {
        lock.unlock();
      }
    } else {
      if (wb->len) {
        XLOGF(DBG, "to flush for o_direct fd  prev off {} len {}", off, wb->off, wb->len);
        if (!co_await flushWriteBuffer(req, pi, *wb, wb->off + wb->len)) {
          co_return;
        }
      }
    }

    auto memh = co_await registeredPayload(buffer);
    if (!memh) {
      XLOGF(CRITICAL, "Failed to allocate RDMA buffer: {}", memh.error());
      handle_error(req, memh);
      co_return;
    }
    auto ret = co_await flushBuf(req, pi, off, *memh, size, false);

    writeLatency.addSample(SteadyClock::now() - start, monitor::TagSet{{monitor::TagKey::kUid, uids}});

    if (ret >= 0) {
      fuse_reply_write(req, ret);
    }
    co_return;
  }

  if (!wb) {
    auto wb2 = std::make_shared<InodeWriteBuf>();
    wb2->buf.resize(writeBufSize);
    auto ret = d.storageClient->registerIOBuffer(wb2->buf.data(), wb2->buf.size());
    if (!ret) {
      handle_error(req, ret);
      co_return;
    }
    wb2->memh.reset(new storage::client::IOBuffer(std::move(*ret)));
    pi->writeBuf = wb2;
    if (!wb) {
      wb = wb2;
    }
  }

  {
    if (wb->len && wb->off + (ssize_t)wb->len != off) {
      XLOGF(DBG, "to flush due to inconsecutive off {} prev off {} len {}", off, wb->off, wb->len);
      if (!co_await flushWriteBuffer(req, pi, *wb, wb->off + wb->len)) {
        co_return;
      }
    }

    if (!wb->len) {
      wb->off = off;
    }

    // From its first full-buffer flush until all of it is in storage, this write is in flight for direct reads;
    // until then its end is not published, since storage may hold only its head.
    WriteTicket inFlight;
    uint64_t flushedVer = 0;
    size_t done = 0;
    do {
      auto cplen = std::min(size - done, wb->buf.size() - wb->len);
      memcpy(wb->buf.data() + wb->len, buf + done, cplen);
      wb->len += cplen;
      done += cplen;
      if (wb->len == wb->buf.size()) {
        XLOGF(DBG, "flush full buf {}", wb->len);
        if (!inFlight) {
          inFlight = WriteTicket::start(pi->directRead, 0);
        }
        auto flushed =
            co_await withRequestInfo(req, flushWriteBuffer(userInfo, pi, *wb, fullFlushAckedEnd(wb->off, off), false));
        if (flushed.hasError()) {
          // The buffer is dropped and this write fails: no longer in flight once the error is replied.
          inFlight.finish();
          handle_error(req, flushed);
          co_return;
        }
        flushedVer = *flushed;
        wb->off = off + done;
      }
    } while (done < size);

    auto published = inFlight && !wb->len;
    if (inFlight || wb->len) {
      auto attr = co_await pi->dynamicAttr.coLock();
      if (published) {
        // The flushes recorded the write time.
        pi->finishWriteLocked(*attr,
                              userInfo,
                              std::move(inFlight),
                              meta::VersionedLength{off + size, flushedVer},
                              std::nullopt,
                              0,
                              std::nullopt);
      } else if (inFlight) {
        // The flush that writes out or drops the tail finishes this write.
        ++wb->pendingFinish;
        inFlight.detach();
      }
      if (size) {
        attr->bufferedAckedEnd =
            joinVersionedLength(attr->bufferedAckedEnd,
                                meta::VersionedLength{off + size, attr->confirmedLength.truncateVer});
      }
      if (wb->len) {
        // notify background task to flush buf and sync
        attr->writer = userInfo.uid;
        attr->writerGid = userInfo.gid;
      }
    }
    if (wb->len || published) {
      (co_await d.dirtyInodes.coLock())->insert(ino);
    }
  }

  writeLatency.addSample(SteadyClock::now() - start, monitor::TagSet{{monitor::TagKey::kUid, uids}});
  fuse_reply_write(req, size);
}

CoTask<void> AsyncFuse::handleFsync(fuse_req_t req,
                                    fuse_ino_t fino,
                                    int datasync,
                                    std::optional<struct fuse_file_info> fi) {
  XLOGF(DBG, "fsync called");
  XLOGF(OP_LOG_LEVEL, "hf3fs_sync(ino={}, datasync={}, pid={})", fino, datasync, fuse_req_ctx(req)->pid);
  if (datasync) {
    record("fdatasync", getRequestContext(req).uid);
  } else {
    record("fsync", getRequestContext(req).uid);
  }

  // virtual files: the serving node's sync hook. FUSE_FSYNC carries no
  // lock_owner - fsync is an explicit persistence request, not a close side
  // effect, so it needs no ownership
  auto ino = real_ino(fino);
  if (ino.isVirt()) {
    auto *fh = fi && fi->fh ? (FileHandle *)fi->fh : nullptr;
    auto *node = virtNodeOf(ino);
    if (!node || !fh || !fh->virt) {
      fuse_reply_err(req, EBADF);
      co_return;
    }
    auto res = co_await withRequestInfo(req, node->sync(*fh->virt, true /*isFsync*/, 0));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      fuse_reply_err(req, 0);
    }
    co_return;
  }

  if (co_await flushAndSync(req,
                            fino,
                            datasync && !d.config->fdatasync_update_length(),
                            datasync ? SyncType::DataSync : SyncType::Fsync,
                            fi.has_value() ? &fi.value() : nullptr)) {
    fuse_reply_err(req, 0);
  }
}

CoTask<void> AsyncFuse::handleFlush(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi) {
  record("flush", getRequestContext(req).uid);
  // virtual files: the serving node's sync hook, flush-flavored, carrying the
  // FLUSH request's lock_owner (the close(2) caller's identity)
  auto ino = real_ino(fino);
  if (ino.isVirt()) {
    auto *fh = fi && fi->fh ? (FileHandle *)fi->fh : nullptr;
    auto *node = virtNodeOf(ino);
    if (!node || !fh || !fh->virt) {
      fuse_reply_err(req, EBADF);
      co_return;
    }
    auto res = co_await withRequestInfo(req, node->sync(*fh->virt, false /*isFsync*/, fi->lock_owner));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      fuse_reply_err(req, 0);
    }
    co_return;
  }

  if (co_await flushAndSync(req, fino, false, SyncType::Flush, fi ? &*fi : nullptr)) {
    fuse_reply_err(req, 0);
  }
}

// handleFlush() of a file with nothing to commit, answered on the dispatching thread. Each step below is one that
// handleFlush(), flushAndSync(fino, false, SyncType::Flush) and sync() take, in their order, with the same locks
// taken without waiting. Wherever they would do more than reply 0, or a lock is contended, it returns false without
// replying, for the asynchronous path.
bool AsyncFuse::tryHandleFlush(fuse_req_t req, fuse_ino_t fino, const struct fuse_file_info &fi) {
  // Scope only: mounts with write buffering (configured at startup) keep the asynchronous path.
  if (d.config->io_bufs().write_buf_size()) {
    return false;
  }
  // handleFlush(): a virtual file goes to its serving node.
  auto ino = real_ino(fino);
  if (ino.isVirt()) {
    return false;
  }

  // flushAndSync(): inodeOf() returns the handle's inode; looking up the inode table would need its lock.
  auto *pi = fi.fh ? ((FileHandle *)fi.fh)->rcinode.get() : nullptr;
  if (!pi || !pi->inode.load()->inode.isFile()) {
    return false;
  }

  {
    // As flushAndSync() computes it for a FLUSH.
    auto exclusive = !d.config->fsync_length_hint();
    InodeIoGate::WriteLock sharedLock;
    InodeIoGate::TruncateLock exclusiveLock;
    if (exclusive) {
      exclusiveLock = InodeIoGate::TruncateLock(pi->ioGate.mutex, std::try_to_lock);
    } else {
      sharedLock = InodeIoGate::WriteLock(pi->ioGate.mutex, std::try_to_lock);
    }
    if (!exclusiveLock && !sharedLock) {
      return false;
    }
    {
      // A buffer with data is flushed, or fails with EROFS for a read-only user.
      std::unique_lock lock(pi->wbMtx, std::try_to_lock);
      if (!lock || (pi->writeBuf && pi->writeBuf->len)) {
        return false;
      }
    }

    // flushAndSync() then erases the inode from the dirty set; skipped here. sync() only returns without a commit
    // when fsynced >= written, and fsynced <= synced <= written, so any dirty membership left is stale: a periodic
    // sync would find the inode clean and send nothing.

    {
      // sync(): nothing written since the last explicit commit; a FLUSH sends nothing.
      std::unique_lock syncLock(pi->syncMtx, std::try_to_lock);
      if (!syncLock) {
        return false;
      }
      auto guard = pi->dynamicAttr.trySharedLock();
      if (!guard || (*guard)->fsynced < (*guard)->written) {
        return false;
      }
    }
  }

  // Every lock above is released before the reply, as flushAndSync() returns before handleFlush() replies: once
  // replied, a RELEASE and FORGET on other threads may free the inode that pi borrows from the handle.
  record("flush", getRequestContext(req).uid);
  fuse_reply_err(req, 0);
  return true;
}

bool AsyncFuse::tryHandleRelease(fuse_req_t req, fuse_ino_t fino, const struct fuse_file_info &fi) {
  const auto ino = real_ino(fino);
  if (ino.isVirt() || (fi.flags & O_ACCMODE) != O_RDONLY || !fi.fh || d.config->io_bufs().write_buf_size()) {
    return false;
  }
  auto *handle = reinterpret_cast<FileHandle *>(fi.fh);
  if (!handle->rcinode || handle->writeLease || handle->virt) {
    return false;
  }

  // With buffering disabled at startup, a read handle has no IO to finish.
  // Keep the inode alive until the release reply, as in the asynchronous path.
  std::unique_ptr<FileHandle> owner(handle);
  XLOGF(OP_LOG_LEVEL, "hf3fs_release(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("release", getRequestContext(req).uid);
  fuse_reply_err(req, 0);
  return true;
}

CoTask<void> AsyncFuse::handleRelease(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi) {
  auto ino = real_ino(fino);

  // virtual files: the serving node's release hook - never an error, never a
  // commit
  if (ino.isVirt()) {
    record("release", getRequestContext(req).uid);
    auto *fh = fi && fi->fh ? (FileHandle *)fi->fh : nullptr;
    SCOPE_EXIT { delete fh; };
    if (fh && fh->virt) {
      if (auto *node = virtNodeOf(ino)) {
        co_await node->release(ino, *fh->virt);
      }
    }
    fuse_reply_err(req, 0);
    co_return;
  }

  // Successful close removes dirty membership only if no buffered or unsynced writes remain.
  XLOGF(OP_LOG_LEVEL, "hf3fs_release(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("release", getRequestContext(req).uid);

  SCOPE_EXIT { delete (FileHandle *)fi->fh; };

  auto &lease = ((FileHandle *)fi->fh)->writeLease;
  auto ptr = co_await inodeOf(*fi, ino);
  if (!ptr) {
    XLOGF(ERR, "hf3fs_release(ino={}): inode not found in list.", ino);
    fuse_reply_err(req, ENOENT);
    co_return;
  }

  auto userInfo = d.requestUserInfo(req);
  auto writable = (fi->flags & O_ACCMODE) == O_WRONLY || (fi->flags & O_ACCMODE) == O_RDWR;
  // Without length hints, the close takes the length from storage (see SyncOutcome).
  auto exclusive = writable && !d.config->fsync_length_hint();
  while (true) {
    InodeIoGate::WriteLock sharedLock;
    InodeIoGate::TruncateLock exclusiveLock;
    if (exclusive) {
      exclusiveLock = co_await ptr->ioGate.mutex.co_scoped_lock();
    } else {
      sharedLock = co_await ptr->ioGate.mutex.co_scoped_lock_shared();
    }
    {
      auto lock = co_await ptr->wbMtx.co_scoped_lock();
      auto wb = ptr->writeBuf;
      if (wb && !wb->len) {
        ptr->writeBuf.reset();
      }
    }

    if (writable) {
      auto res = co_await withRequestInfo(req, close(userInfo, *ptr, lease, exclusive));
      if (res.hasError()) {
        handle_error(req, res);
        co_return;
      }
      if (res->needExclusive) {
        exclusive = true;
        continue;
      }
    }
    break;
  }

  fuse_reply_err(req, 0);
}

CoTask<void> AsyncFuse::handleOpendir(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi) {
  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_opendir(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("opendir", getRequestContext(req).uid);

  fi->fh = (uintptr_t) new DirHandle{d.dirHandle.fetch_add(1), fuse_req_ctx(req)->pid, false};
  ((DirHandle *)fi->fh)->ino = ino;

  if (ino.isVirt()) {
    if (auto *node = virtNodeOf(ino)) {
      co_await node->opendir(*(DirHandle *)fi->fh);
    }
  }

  if (fuse_reply_open(req, &fi.value()) < 0) {
    // An interrupted open receives no RELEASEDIR from the kernel.
    auto *dh = (DirHandle *)fi->fh;
    if (ino.isVirt()) {
      if (auto *node = virtNodeOf(ino)) {
        co_await node->releasedir(*dh);
      }
    }
    delete dh;
  }
  co_return;
}

CoTask<void> AsyncFuse::handleReleasedir(fuse_req_t req, fuse_ino_t fino, std::optional<struct fuse_file_info> fi) {
  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_releasedir(ino={}, fh={}, pid={})", ino, fi->fh, fuse_req_ctx(req)->pid);
  record("releasedir", getRequestContext(req).uid);

  auto dh = (DirHandle *)fi->fh;

  {
    // drop the streaming listing; any coroutine still paging through it holds
    // its own shared_ptr and finishes against that copy
    auto lock = co_await d.readdirResultsMutex.co_scoped_lock();
    auto it = d.readdirResults.find(dh->dirId);
    if (it != d.readdirResults.end()) {
      d.readdirResults.erase(it);
    }
  }

  if (ino.isVirt()) {
    if (auto *node = virtNodeOf(ino)) {
      co_await node->releasedir(*dh);
    }
  }

  delete dh;

  fuse_reply_err(req, 0);
}

CoTask<void> AsyncFuse::handleStatfs(fuse_req_t req, fuse_ino_t fino) {
  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_statfs(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("statfs", getRequestContext(req).uid);

  auto userInfo = d.requestUserInfo(req);
  auto res = co_await withRequestInfo(req, d.metaClient->statFs(userInfo));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    struct ::statvfs buf;
    memset(&buf, 0, sizeof(buf));
    // to see if we enlarge the block size and reads/writes will be merged to bigger blocks
    buf.f_bsize = buf.f_frsize = 2 << 20;  // 512 << 10;
    buf.f_blocks = res.value().capacity / buf.f_bsize;
    buf.f_bfree = res.value().free / buf.f_bsize;
    buf.f_bavail = buf.f_bfree;  // TODO: quota
    buf.f_namemax = NAME_MAX;
    fuse_reply_statfs(req, &buf);
  }
}

#ifndef FUSE_READ_ONLY
CoTask<void> AsyncFuse::handleCreate(fuse_req_t req,
                                     fuse_ino_t fparent,
                                     const std::string name,
                                     mode_t mode,
                                     std::optional<struct fuse_file_info> fi) {
  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }

  auto parent = real_ino(fparent);

  XLOGF(OP_LOG_LEVEL, "hf3fs_create(ino={}, name={}, mode={}, pid={})", parent, name, mode, fuse_req_ctx(req)->pid);
  record("create", getRequestContext(req).uid);

  // Linux only sends FUSE_CREATE for regular files, and ENOSYS would make it
  // permanently disable FUSE_CREATE on this connection.
  if (!S_ISREG(mode)) {
    fuse_reply_err(req, EPERM);
    co_return;
  }

  // one dispatch for both layers: create semantics are the node's business
  // (the existing virtual dirs keep the default kNoPermission -> EPERM, the
  // blob node mints the entry and its open handle in one shot; like lookup,
  // the hook pre-credits the kernel's reference and there is no add_entry)
  auto disp = co_await dirContentNodeOf(parent);
  if (disp.node) {
    auto res = co_await withRequestInfo(req, disp.node->create(parent, name, mode, fi->flags, userInfo));
    if (res.hasError()) {
      handle_error(req, res);
      co_return;
    }
    auto &[attrs, handle] = *res;
    struct fuse_entry_param e;
    init_entry(&e, d.userConfig.getConfig(userInfo).attr_timeout(), d.userConfig.getConfig(userInfo).entry_timeout());
    fillVirtEntry(&e, attrs);
    fi->direct_io = handle->directIo;
    fi->keep_cache = handle->keepCache;
    fi->parallel_direct_writes = handle->parallelDirectWrites;
    fi->fh = (uintptr_t)(new FileHandle{nullptr, (bool)(fi->flags & O_DIRECT), nullptr, std::move(handle)});
    if (fuse_reply_create(req, &e, &fi.value()) < 0) {
      // Failed delivery transfers neither the handle nor its lookup credit.
      auto *fh = (FileHandle *)fi->fh;
      if (auto *node = virtNodeOf(attrs.id)) {
        co_await node->release(attrs.id, *fh->virt);
        co_await node->forget(attrs.id, 1);
      }
      delete fh;
    }
    co_return;
  }
  if (disp.virtId) {
    // an unassigned virtual id; never leak it to the meta service
    fuse_reply_err(req, EPERM);
    co_return;
  }

  auto timestamp = SteadyClock::now();
  auto nameTag = sessionlessNameTag(name);
  auto res = co_await withRequestInfo(req,
                                      d.metaClient->createV2(userInfo,
                                                             parent,
                                                             name,
                                                             meta::Permission(mode & ALLPERMS),
                                                             fi->flags,
                                                             UtcClock::now(),
                                                             nameTag.value_or(false)));
  if (res.hasError()) {
    handle_error(req, res);
  } else {
    struct fuse_entry_param e;
    init_entry(&e,
               createdByRequest(fi->flags, res->needTruncate) ? d.userConfig.getConfig(userInfo).attr_timeout() : 0,
               d.userConfig.getConfig(userInfo).entry_timeout());
    co_await add_entry(res->inode, &e, timestamp, res->inode.isFile() ? nameTag : std::nullopt);

    auto ptr = co_await inodeOf(*fi, res->inode.id);
    if (res->needTruncate) {
      auto truncated = co_await withRequestInfo(req, truncate(userInfo, ptr, 0, &*res));
      if (truncated.hasError()) {
        if (res->lease) co_await closeUngated(userInfo, *ptr, std::move(res->lease));
        co_await remove_entry(res->inode.id, 1);
        handle_error(req, truncated);
        co_return;
      }
      res->inode = *truncated;
      co_await ptr->mergeLocalTimes(res->inode, d.config->time_granularity());
      fillLinuxStat(e.attr, res->inode);
    }

    fi->direct_io = (!d.userConfig.getConfig(userInfo).enable_read_cache() || fi->flags & O_DIRECT) ? 1 : 0;
    fi->parallel_direct_writes = true;
    fi->keep_cache = d.userConfig.getConfig(userInfo).file_keep_cache();
    auto readSession =
        d.config->read_sessions().enable() ? d.readSessions.pin(res->inode.id) : ReadSessionRegistry::Pin{};
    fi->fh = (uintptr_t)(new FileHandle{ptr,
                                        (bool)(fi->flags & O_DIRECT),
                                        std::move(res->lease),
                                        nullptr,
                                        std::move(readSession),
                                        (bool)fi->direct_io,
                                        ptr->userOpens.open(userInfo.uid, fi->flags)});
    XLOGF(DBG, "{}created in o direct mode", fi->flags & O_DIRECT ? "" : "not ");
    if (fuse_reply_create(req, &e, &fi.value()) < 0) {
      auto *fh = (FileHandle *)fi->fh;
      if (fh->writeLease) co_await closeUngated(userInfo, *ptr, std::move(fh->writeLease));
      delete fh;
      co_await remove_entry(res->inode.id, 1);
    }
  }
}
#endif

CoTask<void> AsyncFuse::handleIoctl(fuse_req_t req,
                                    fuse_ino_t fino,
                                    unsigned int cmd,
                                    void *arg,
                                    std::optional<struct fuse_file_info> fi,
                                    unsigned flags,
                                    std::vector<char> in_buf_vec,
                                    size_t out_bufsz) {
  const void *in_buf = in_buf_vec.data();
  size_t in_bufsz = in_buf_vec.size();

  auto ino = real_ino(fino);

  XLOGF(OP_LOG_LEVEL, "hf3fs_ioctl(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("ioctl", getRequestContext(req).uid);

  if (cmd == lib::fuse::HF3FS_IOC_IOR_POLL) {
    if (ino != InodeId::iorPoll()) {
      fuse_reply_err(req, ENOTSUP);
      co_return;
    }
    auto *fh = fi && fi->fh ? reinterpret_cast<FileHandle *>(fi->fh) : nullptr;
    auto *node = virtNodeOf(ino);
    if (!node || !fh || !fh->virt || out_bufsz != 0) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    auto res = co_await node->ioctl(*fh->virt, cmd, in_buf_vec);
    if (res.hasError())
      handle_error(req, res);
    else
      fuse_reply_ioctl(req, 0, nullptr, 0);
    co_return;
  }

  if (hf3fs::lib::fuse::isHf3fsIocMetaJson(cmd)) {
    auto capacity = _IOC_SIZE(cmd);
    if (in_bufsz != capacity || out_bufsz != capacity) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    if (!fi || !fi->fh) {
      fuse_reply_err(req, EBADF);
      co_return;
    }
    if (ino == InodeId::metaJson()) {
      // Only this regular virtual file carries a MetaJsonNode session. Directory
      // handles have a different type and must never be cast to FileHandle.
      auto *fh = reinterpret_cast<FileHandle *>(fi->fh);
      auto *node = virtNodeOf(ino);
      if (!fh->virt || !node) {
        fuse_reply_err(req, EBADF);
        co_return;
      }
      if (capacity == 0) {
        auto result = co_await withRequestInfo(req, node->ioctl(*fh->virt, cmd, in_buf_vec));
        if (result.hasError()) {
          handle_error(req, result);
        } else {
          fuse_reply_ioctl(req, 0, nullptr, 0);
        }
        co_return;
      }
      auto payload = MetaJsonIoctl::request(in_buf_vec, capacity);
      if (payload.hasError()) {
        handle_error(req, payload);
        co_return;
      }
      auto *metaJson = static_cast<MetaJsonNode *>(node);
      if (auto enter = metaJson->enterInline(*fh->virt); enter.hasError()) {
        handle_error(req, enter);
        co_return;
      }
      auto user = d.requestUserInfo(req);
      bool readonly = d.userConfig.readonly(user);
#ifdef FUSE_READ_ONLY
      readonly = true;
#endif
      auto result =
          co_await withRequestInfo(req, d.metaClient->jsonRequest(user, std::move(*payload), readonly, capacity - 1));
      if (result.hasError()) {
        handle_error(req, result);
        co_return;
      }
      for (auto target : result->invalidatedInodes) {
        if (!target.isVirt()) notify_inval_inode(target);
      }
      auto output = MetaJsonIoctl::response(result->payload, capacity);
      if (output.hasError()) {
        handle_error(req, output);
      } else {
        fuse_reply_ioctl(req, 0, output->data(), output->size());
      }
      co_return;
    }
    // Bound inline requests use the kernel inode, never a JSON target field.
    if (ino.isVirt()) {
      fuse_reply_err(req, ENOTSUP);
      co_return;
    }
    auto payload = MetaJsonIoctl::request(in_buf_vec, capacity);
    if (payload.hasError()) {
      handle_error(req, payload);
      co_return;
    }
    auto user = d.requestUserInfo(req);
    bool readonly = d.userConfig.readonly(user);
#ifdef FUSE_READ_ONLY
    readonly = true;
#endif
    auto result =
        co_await withRequestInfo(req,
                                 d.metaClient->jsonRequest(user, std::move(*payload), readonly, capacity - 1, ino));
    if (result.hasError()) {
      // An operation such as chown may have changed the bound inode before the reply failed.
      notify_inval_inode(ino);
      handle_error(req, result);
      co_return;
    }
    if (result->invalidatedInodes.empty()) {
      // Old Meta servers do not populate invalidatedInodes: fall back to invalidating the bound inode.
      notify_inval_inode(ino);
    } else {
      for (auto target : result->invalidatedInodes) {
        if (!target.isVirt()) notify_inval_inode(target);
      }
    }
    auto output = MetaJsonIoctl::response(result->payload, capacity);
    if (output.hasError()) {
      handle_error(req, output);
    } else {
      fuse_reply_ioctl(req, 0, output->data(), output->size());
    }
    co_return;
  }

  // This handle-only command has a fixed uint32_t payload, also for compat callers.
  // Dispatch before the virtual-inode guard; it must never reach the meta path.
  if (cmd == hf3fs::lib::fuse::HF3FS_IOC_BLOB_SET_COMMIT_MODE) {
    // Check the serving tag before reading fh: virtual directories carry a
    // DirHandle, not a FileHandle, and cannot accept this per-blob command.
    if (!ino.isBlobEntry()) {
      fuse_reply_err(req, ENOTSUP);
      co_return;
    }
    auto *fh = fi && fi->fh ? (FileHandle *)fi->fh : nullptr;
    auto *node = virtNodeOf(ino);
    if (!node || !fh || !fh->virt) {
      fuse_reply_err(req, EBADF);
      co_return;
    }
    auto res = co_await withRequestInfo(req, node->ioctl(*fh->virt, cmd, in_buf_vec));
    if (res.hasError()) {
      handle_error(req, res);
    } else {
      fuse_reply_ioctl(req, 0, nullptr, 0);
    }
    co_return;
  }

  // The no-payload enable command has an identical native/compat ABI.
  if ((flags & FUSE_IOCTL_COMPAT) && cmd != hf3fs::lib::fuse::HF3FS_IOC_ENABLE_LAZY_EOF) {
    fuse_reply_err(req, ENOSYS);
    co_return;
  }

  auto userInfo = d.requestUserInfo(req);

  // ino-dependent commands on virtual inodes would leak a virtual id to the
  // meta service (`cp -a` issues FS_IOC_GETFLAGS on every file); only the
  // mount-scoped informational commands stay available on any inode
  switch (cmd) {
    case hf3fs::lib::fuse::HF3FS_IOC_GET_MOUNT_NAME:
    case hf3fs::lib::fuse::HF3FS_IOC_GET_PATH_OFFSET:
    case hf3fs::lib::fuse::HF3FS_IOC_GET_MAGIC_NUM:
    case hf3fs::lib::fuse::HF3FS_IOC_GET_IOCTL_VERSION:
      break;
    default:
      if (ino.isVirt()) {
        fuse_reply_err(req, ENOTSUP);
        co_return;
      }
  }

  // HF3FS_IOC_CREATE_BLOB_DIR carries a variable-length JSON payload, so its ioctl
  // size field is the byte length and the command cannot be a switch case: match
  // it with the size bits masked off (lib/api/fuse.h).
  if (hf3fs::lib::fuse::isHf3fsIocCreateBlobDir(cmd)) {
    if (d.userConfig.readonly(userInfo)) {
      fuse_reply_err(req, EROFS);
      co_return;
    }
    // the fuse-side gate: off = not a single request reaches meta
    if (!d.blobDirActive()) {
      fuse_reply_err(req, ENOTSUP);
      co_return;
    }

    // parse + validate the JSON document (all keys optional except "name")
    folly::dynamic doc;
    try {
      doc = folly::parseJson(std::string(in_buf_vec.data(), in_buf_vec.size()));
    } catch (const std::exception &) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    if (!doc.isObject()) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }

    const auto *namePtr = doc.get_ptr("name");
    if (namePtr == nullptr || !namePtr->isString()) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    const auto &nameStr = namePtr->asString();
    if (nameStr.empty() || nameStr.size() > NAME_MAX || nameStr.find('/') != std::string::npos ||
        nameStr.find('\0') != std::string::npos) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    auto name = Path(nameStr);

    // perm is optional and defaults to 0755 (there is no umask on the ioctl path)
    uint32_t perm = 0755;
    if (const auto *permPtr = doc.get_ptr("perm"); permPtr != nullptr) {
      if (!permPtr->isInt() || permPtr->asInt() < 0) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      perm = (uint32_t)permPtr->asInt() & ALLPERMS;
    }

    // the layout keys are a unit: all absent/zero inherits the parent directory's
    // layout, all three non-zero specifies one explicitly; anything partial has no
    // sane default (this mirrors the old fixed-struct arg)
    constexpr uint64_t kUint32Max = (uint64_t{1} << 32) - 1;
    uint64_t chunkSize = 0, stripeSize = 0, chainTableId = 0;
    auto readLayoutKey = [&doc](const char *key, uint64_t &out) -> bool {
      const auto *v = doc.get_ptr(key);
      if (v == nullptr) {
        return true;  // absent key is treated as 0
      }
      if (!v->isInt() || v->asInt() < 0 || (uint64_t)v->asInt() > kUint32Max) {
        return false;
      }
      out = (uint64_t)v->asInt();
      return true;
    };
    if (!readLayoutKey("chunkSize", chunkSize) || !readLayoutKey("stripeSize", stripeSize) ||
        !readLayoutKey("chainTableId", chainTableId)) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    auto explicitLayout = chunkSize || stripeSize || chainTableId;
    if (explicitLayout && !(chunkSize && stripeSize && chainTableId)) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }

    std::optional<meta::Layout> layout;
    if (explicitLayout) {
      layout =
          meta::Layout::newEmpty(flat::ChainTableId((uint32_t)chainTableId), (uint32_t)chunkSize, (uint32_t)stripeSize);
    }

    auto res = co_await withRequestInfo(req,
                                        d.metaClient->mkdirs(userInfo,
                                                             ino,
                                                             name,
                                                             meta::Permission(perm),
                                                             false /*recursive*/,
                                                             std::move(layout),
                                                             true /*blobDir*/));
    if (res.hasError()) {
      handle_error(req, res);
      co_return;
    }
    // Drop any cached negative dentry before replying so the next lookup sees the new dir.
    // Always invalidate: the dcache is shared by all users of the mount, and negative_timeout
    // is per-user and hot-updated, so the requester's current value cannot tell whether a
    // negative dentry seeded by another user, or before a config change, is still cached.
    d.notifier.add([parent = ino, name, req]() {
      notify_inval_entry(parent, name.string());
      fuse_reply_ioctl(req, 0, nullptr, 0);
    });
    co_return;
  }

  switch (cmd) {
    case FS_IOC_GETFLAGS: {
      if (out_bufsz < sizeof(int)) {
        struct iovec iov = {arg, sizeof(int)};
        fuse_reply_ioctl_retry(req, nullptr, 0, &iov, 1);
      } else {
        auto res = co_await withRequestInfo(req, d.metaClient->stat(userInfo, ino, {}, false));
        if (res.hasError()) {
          handle_error(req, res);
        } else {
          int iflags = res->acl.iflags;
          fuse_reply_ioctl(req, 0, &iflags, sizeof(iflags));
        }
      }
      break;
    }
    case FS_IOC_SETFLAGS: {
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        break;
      }
      if (in_bufsz < sizeof(int)) {
        fuse_reply_err(req, EINVAL);
      } else {
        int iflags = *(int *)in_buf;
        auto res = co_await withRequestInfo(req, d.metaClient->setIFlags(userInfo, ino, meta::IFlags(iflags)));
        if (res.hasError()) {
          handle_error(req, res);
        } else {
          fuse_reply_ioctl(req, 0, nullptr, 0);
        }
      }
      break;
    }
    case FS_IOC_FSGETXATTR: {
      if (out_bufsz < sizeof(fsxattr)) {
        struct iovec iov = {arg, sizeof(fsxattr)};
        fuse_reply_ioctl_retry(req, nullptr, 0, &iov, 1);
      } else {
        auto res = co_await withRequestInfo(req, d.metaClient->stat(userInfo, ino, {}, false));
        if (res.hasError()) {
          handle_error(req, res);
        } else {
          fsxattr xattr{};
          if (res->acl.iflags & FS_IMMUTABLE_FL) {
            xattr.fsx_xflags |= FS_XFLAG_IMMUTABLE;
          }
          fuse_reply_ioctl(req, 0, &xattr, sizeof(xattr));
        }
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_GET_MOUNT_NAME: {
      if (!out_bufsz) {
        struct iovec iov = {arg, sizeof(hf3fs::lib::fuse::Hf3fsIoctlGetMountNameArg)};
        fuse_reply_ioctl_retry(req, nullptr, 0, &iov, 1);
      } else {
        hf3fs::lib::fuse::Hf3fsIoctlGetMountNameArg ret;
        strcpy(ret.str, d.fuseMount.c_str());
        fuse_reply_ioctl(req, 0, &ret, sizeof(ret));
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_GET_PATH_OFFSET: {
      if (!out_bufsz) {
        struct iovec iov = {arg, sizeof(uint32_t)};
        fuse_reply_ioctl_retry(req, nullptr, 0, &iov, 1);
      } else {
        uint32_t offset = d.fuseMountpoint.size();
        fuse_reply_ioctl(req, 0, &offset, sizeof(offset));
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_GET_MAGIC_NUM: {
      if (!out_bufsz) {
        struct iovec iov = {arg, sizeof(uint32_t)};
        XLOGF(INFO, "HF3FS_IOC_GET_MAGIC_NUM !out_bufsz");
        fuse_reply_ioctl_retry(req, nullptr, 0, &iov, 1);
      } else {
        uint32_t magic = HF3FS_SUPER_MAGIC;
        fuse_reply_ioctl(req, 0, &magic, sizeof(magic));
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_GET_IOCTL_VERSION: {
      // add a get version ioctl, application can check ioctl cmd is supported or not
      if (!out_bufsz) {
        struct iovec iov = {arg, sizeof(uint32_t)};
        fuse_reply_ioctl_retry(req, nullptr, 0, &iov, 1);
      } else {
        uint32_t version = 1;
        fuse_reply_ioctl(req, 0, &version, sizeof(version));
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_RECURSIVE_RM: {
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        break;
      }
      auto guard = recordRemoval("ioctl_recursive_rm", userInfo.uid.toUnderType());
      auto res = co_await withRequestInfo(req, [this, &userInfo, ino]() -> CoTryTask<void> {
        auto res = co_await d.metaClient->getRealPath(userInfo, ino, std::nullopt, true);
        if (res.hasError()) {
          co_return makeError(res.error());
        }
        co_return co_await d.metaClient->remove(userInfo, InodeId::root(), *res, true);
      }());
      if (res.hasError()) {
        guard.reportWithCode(res.error().code());
        handle_error(req, res);
      } else {
        fuse_reply_ioctl(req, 0, nullptr, 0);
        guard.succ();
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_ENABLE_LAZY_EOF: {
      if (in_bufsz != 0 || out_bufsz != 0) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        co_return;
      }
      // Directory ioctls carry DirHandle, not FileHandle.
      if ((flags & FUSE_IOCTL_DIR) || !fi || !fi->fh) {
        fuse_reply_err(req, EBADF);
        co_return;
      }
      auto *handle = reinterpret_cast<FileHandle *>(fi->fh);
      if (!handle->rcinode || !handle->writeLease || !handle->rcinode->inode.load()->inode.isFile()) {
        fuse_reply_err(req, EBADF);
        co_return;
      }
      // This only selects a per-file client policy. Later DataSyncs carry it to
      // Meta, which owns the persistent state and may decline it.
      handle->rcinode->allowLazyEof.store(true, std::memory_order_relaxed);
      fuse_reply_ioctl(req, 0, nullptr, 0);
      co_return;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_FSYNC: {
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        break;
      }
      auto userInfo = d.requestUserInfo(req);
      auto pi = co_await inodeOf(ino);
      // Directory ioctls carry DirHandle, not FileHandle.
      auto *file = fi && !(flags & FUSE_IOCTL_DIR) ? &*fi : nullptr;
      auto res = co_await flushAndSync(req, linux_ino(ino), false, SyncType::ForceFsync, file);
      notify_inval_inode(ino);
      if (res) {
        fuse_reply_ioctl(req, 0, nullptr, 0);
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_HARDLINK: {
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        break;
      }
      auto newParent = InodeId(((hf3fs::lib::fuse::Hf3fsIoctlHardlinkArg *)in_buf)->ino);
      const char *name = ((hf3fs::lib::fuse::Hf3fsIoctlHardlinkArg *)in_buf)->str;
      // str is not guaranteed to be NUL terminated within the struct
      auto nameLen = strnlen(name, sizeof(hf3fs::lib::fuse::Hf3fsIoctlHardlinkArg::str));
      auto res = co_await withRequestInfo(
          req,
          d.metaClient->hardLink(userInfo, ino, std::nullopt, newParent, Path(std::string(name, nameLen)), false));
      if (res.hasError()) {
        handle_error(req, res);
      } else {
        fuse_reply_ioctl(req, 0, nullptr, 0);
      }
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_PUNCH_HOLE: {
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        break;
      }
      auto arg = (hf3fs::lib::fuse::Hf3fsIoctlPunchHoleArg *)in_buf;
      if (arg->n < 0 || arg->n > HF3FS_IOCTL_PUNCH_HOLE_MAX) {
        fuse_reply_err(req, EINVAL);
        break;
      }
      auto pi = co_await inodeOf(ino);
      auto inode = pi->inode.load()->inode;
      auto file = inode.asFile();
      auto chunkSize = file.layout.chunkSize;
      // Reject unaligned ranges before removing anything.
      for (int i = 0; i < arg->n; i++) {
        if (arg->start[i] % chunkSize != 0 || arg->end[i] % chunkSize != 0) {
          fuse_reply_err(req, EINVAL);
          co_return;
        }
      }
      // Exact single-chunk removes go through the storage client's update path, which shares the
      // write concurrency limits with regular writes. Send them in sequential rounds of at most
      // punch_hole_batch_chunks to bound each round's outstanding removes; 0 sends them all in one
      // round. A failed round stops the punch with earlier rounds already removed; punching is
      // idempotent, so callers can retry.
      const size_t batchChunks = d.config->punch_hole_batch_chunks();
      std::vector<storage::client::RemoveChunksOp> removeOps;
      if (batchChunks != 0) {
        removeOps.reserve(batchChunks);
      }
      // Replies to req and returns false on failure.
      auto removeBatch = [&]() -> CoTask<bool> {
        auto res = co_await withRequestInfo(req, d.storageClient->removeChunks(removeOps, userInfo));
        if (res.hasError()) {
          handle_error(req, res);
          co_return false;
        }
        for (auto &op : removeOps) {
          if (!op.status().isOK()) {
            XLOGF(ERR,
                  "punch hole of {} failed to remove {} on {}: {}",
                  ino,
                  op.range.begin,
                  op.chainId(),
                  op.status());
            fuse_reply_err(req, EIO);
            co_return false;
          }
        }
        removeOps.clear();
        co_return true;
      };
      auto routingInfo = d.mgmtdClient->getRoutingInfo();
      for (int i = 0; i < arg->n; i++) {
        for (size_t off = arg->start[i]; off < arg->end[i]; off += chunkSize) {
          auto chainId = file.getChainId(inode, off, *routingInfo->raw());
          if (chainId.hasError()) {
            handle_error(req, chainId);
            co_return;
          }
          auto chunkId = file.getChunkId(ino, off);
          if (chunkId.hasError()) {
            handle_error(req, chunkId);
            co_return;
          }
          storage::ChunkId begin(*chunkId);
          auto end = begin.rangeEndForCurrentChunk();
          removeOps.push_back(d.storageClient->createRemoveOp(*chainId, std::move(begin), std::move(end)));
          if (batchChunks != 0 && removeOps.size() == batchChunks && !co_await removeBatch()) {
            co_return;
          }
        }
      }
      if (!removeOps.empty() && !co_await removeBatch()) {
        co_return;
      }
      fuse_reply_ioctl(req, 0, nullptr, 0);
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_MOVE: {
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        break;
      }
      if (in_bufsz != sizeof(hf3fs::lib::fuse::Hf3fsIoctlMove)) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      auto move = (const hf3fs::lib::fuse::Hf3fsIoctlMove *)(in_buf);
      auto srcParent = real_ino(move->srcParent);
      auto srcName = Path(getCString(move->srcName, NAME_MAX));
      auto dstParent = real_ino(move->dstParent);
      auto dstName = Path(getCString(move->dstName, NAME_MAX));
      auto moveToTrash = move->moveToTrash;
      if (srcParent != ino) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      if (srcName.has_parent_path() || dstName.has_parent_path()) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      auto guard = recordRemoval(moveToTrash ? "ioctl_move_trash" : "ioctl_move", userInfo.uid.toUnderType());
      auto res =
          co_await withRequestInfo(req,
                                   d.metaClient->rename(userInfo, srcParent, srcName, dstParent, dstName, moveToTrash));
      if (res.hasError()) {
        guard.reportWithCode(res.error().code());
        handle_error(req, res);
        co_return;
      }
      d.notifier.add([srcParent, dstParent, srcName, dstName, req, guard = std::move(guard)]() mutable {
        notify_inval_entry(srcParent, srcName.string());
        notify_inval_entry(dstParent, dstName.string());
        fuse_reply_ioctl(req, 0, nullptr, 0);
        guard.succ();
      });
      break;
    }
    case hf3fs::lib::fuse::HF3FS_IOC_REMOVE: {
      if (d.userConfig.readonly(userInfo)) {
        fuse_reply_err(req, EROFS);
        break;
      }
      if (in_bufsz != sizeof(hf3fs::lib::fuse::Hf3fsIoctlRemove)) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      auto remove = (const hf3fs::lib::fuse::Hf3fsIoctlRemove *)(in_buf);
      auto parent = real_ino(remove->parent);
      auto name = Path(getCString(remove->name, NAME_MAX));
      auto recursive = remove->recursive;
      if (parent != ino) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      if (name.has_parent_path()) {
        fuse_reply_err(req, EINVAL);
        co_return;
      }
      auto guard = recordRemoval(recursive ? "ioctl_remove_recursive" : "ioctl_remove", userInfo.uid.toUnderType());
      auto res = co_await withRequestInfo(req, d.metaClient->remove(userInfo, parent, name, recursive));
      if (res.hasError()) {
        guard.reportWithCode(res.error().code());
        handle_error(req, res);
        co_return;
      }
      d.notifier.add([parent, name, req, guard = std::move(guard)]() mutable {
        notify_inval_entry(parent, name.string());
        fuse_reply_ioctl(req, 0, nullptr, 0);
        guard.succ();
      });
      break;
    }
    default:
      fuse_reply_err(req, EINVAL);
  }
}

CoTask<void> AsyncFuse::handleReaddir(fuse_req_t req,
                                      fuse_ino_t fino,
                                      size_t size,
                                      off_t off,
                                      std::optional<struct fuse_file_info> fi) {
  static constexpr off_t kOffsetBegin = 2;
  if (off > kOffsetBegin) {
    off -= kOffsetBegin;
  }
  auto ino = real_ino(fino);

  auto did = ((DirHandle *)fi->fh)->dirId;

  XLOGF(OP_LOG_LEVEL,
        "hf3fs_readdir(ino={}, size={}, off={}, fh={}, pid={})",
        ino,
        size,
        off,
        did,
        fuse_req_ctx(req)->pid);
  record("readdir", getRequestContext(req).uid);

  auto userInfo = d.requestUserInfo(req);

  // a virtual dir (tag-dispatched) or a real dir claimed by content:
  // its listing snapshot lives on the dir handle itself, taken on the first
  // call and paged through by offset continuations of either readdir flavor
  auto disp = co_await dirContentNodeOf(ino);
  if (disp.node || disp.virtId) {
    auto *dh = (DirHandle *)fi->fh;
    auto snapshot = co_await ensureVirtEntries(req, *dh, ino, disp.node, userInfo);
    if (!snapshot) {
      co_return;  // error already replied
    }

    const auto &entries = *snapshot;
    auto rem = size;
    auto buf = std::make_unique<char[]>(size);
    auto p = buf.get();
    for (auto i = off; (size_t)i < entries.size(); i++) {
      const auto &ent = entries[i];
      struct stat st;
      memset(&st, 0, sizeof(st));
      st.st_ino = linux_ino(ent.attrs.id);
      st.st_mode = ent.attrs.mode;
      auto entsize = fuse_add_direntry(req, p, rem, ent.name.c_str(), &st, i + 1 + kOffsetBegin);
      if (entsize > rem) {
        break;
      }
      p += entsize;
      rem -= entsize;
    }
    fuse_reply_buf(req, buf.get(), size - rem);
    co_return;
  }

  // a real dir: entries are materialized from the meta service a page at a
  // time, only as far as this offset reaches, and kept on the dir handle so an
  // offset continuation pages through the same listing
  auto state = co_await ensureReaddirState(req, did, ino, userInfo, off);
  if (!state) {
    co_return;  // error already replied
  }

  // hold the handle's lock for the whole reply: a concurrent request on the same
  // handle must not append to entries while this one indexes them
  auto replyLock = co_await state->mutex.co_scoped_lock();

  auto rem = size;
  auto buf = std::make_unique<char[]>(size);
  auto p = buf.get();

  const auto &entries = state->entries;

  for (auto i = off; (size_t)i < entries.size(); i++) {
    const auto &ent = entries[i];

    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_ino = linux_ino(ent.id);
    st.st_mode = entryTypeMode(ent);

    auto entsize = fuse_add_direntry(req, p, rem, ent.name.data(), &st, i + 1 + kOffsetBegin);
    if (entsize > rem) {
      break;
    }
    p += entsize;
    rem -= entsize;
  }

  fuse_reply_buf(req, buf.get(), size - rem);
}

CoTask<void> AsyncFuse::handleReaddirplus(fuse_req_t req,
                                          fuse_ino_t fino,
                                          size_t size,
                                          off_t off,
                                          std::optional<struct fuse_file_info> fi) {
  static constexpr off_t kOffsetBegin = 2;
  if (off > kOffsetBegin) {
    off -= kOffsetBegin;
  }
  auto ino = real_ino(fino);

  auto did = ((DirHandle *)fi->fh)->dirId;

  XLOGF(OP_LOG_LEVEL,
        "hf3fs_readdirplus(ino={}, size={}, off={}, fh={}, pid={})",
        ino,
        size,
        off,
        did,
        fuse_req_ctx(req)->pid);
  record("readdirplus", getRequestContext(req).uid);

  auto userInfo = d.requestUserInfo(req);

  // a virtual dir (tag-dispatched) or a real dir claimed by content:
  // Keep the directory's name/id snapshot, but fetch current attributes for
  // this page. getChildrenAttrs owns the delivery credits until a successful reply
  // transfers them to the kernel (VirtNode.h accounting contract). Replies
  // cache attributes while entry_timeout 0 forces names to be revalidated.
  auto disp = co_await dirContentNodeOf(ino);
  if (disp.node || disp.virtId) {
    auto *dh = (DirHandle *)fi->fh;
    auto snapshot = co_await ensureVirtEntries(req, *dh, ino, disp.node, userInfo);
    if (!snapshot) {
      co_return;  // error already replied
    }

    const auto &entries = *snapshot;
    auto rem = size;
    auto buf = std::make_unique<char[]>(size);
    auto p = buf.get();

    // Select the entire page before acquiring credits. Directory entry size
    // depends only on the name, so fresh attributes cannot change what fits.
    size_t last = off;
    size_t pageSize = 0;
    while (last < entries.size()) {
      auto entsize = fuse_add_direntry_plus(req, nullptr, 0, entries[last].name.c_str(), nullptr, 0);
      if (entsize > size - pageSize) {
        break;
      }
      pageSize += entsize;
      ++last;
    }

    if (last == (size_t)off) {
      fuse_reply_buf(req, nullptr, 0);
      co_return;
    }
    std::vector<InodeId> ids;
    ids.reserve(last - off);
    for (size_t i = off; i < last; ++i) {
      ids.push_back(entries[i].attrs.id);
    }
    auto batch = co_await withRequestInfo(req, disp.node->getChildrenAttrs(ids, userInfo, /*retain=*/true));
    if (batch.hasError()) {
      handle_error(req, batch);
      co_return;
    }
    if (batch->attrs.size() != ids.size()) {
      XLOGF(DFATAL, "virtual getChildrenAttrs returned {} results for {} ids", batch->attrs.size(), ids.size());
      fuse_reply_err(req, EIO);
      co_return;
    }

    for (size_t i = off; i < last; ++i) {
      const auto &ent = entries[i];
      struct fuse_entry_param e {};
      if (const auto &attrs = batch->attrs[i - off]) {
        init_entry(&e,
                   attrs->isSymlink() ? d.userConfig.getConfig(userInfo).symlink_timeout()
                                      : d.userConfig.getConfig(userInfo).attr_timeout(),
                   0);
        fillVirtEntry(&e, *attrs);
        e.entry_timeout = 0;  // override any node-specific entry timeout
      } else {
        // The inode vanished or its old binding is no longer published.
        // Preserve d_ino/d_type, but nodeid 0 publishes no attrs or credit.
        e.attr.st_ino = linux_ino(ent.attrs.id);
        e.attr.st_mode = ent.attrs.mode;
      }
      auto entsize = fuse_add_direntry_plus(req, p, rem, ent.name.c_str(), &e, i + 1 + kOffsetBegin);
      if (entsize > rem) {
        XLOGF(DFATAL, "pre-sized virtual readdirplus page does not fit");
        fuse_reply_err(req, EIO);
        co_return;  // no reply was delivered; return every batch credit
      }
      p += entsize;
      rem -= entsize;
    }
    // -ENOENT is normal when a request is interrupted or the connection
    // aborts. libfuse frees req even on failure; do not access it again.
    const auto replyResult = fuse_reply_buf(req, buf.get(), size - rem);
    if (replyResult == 0) {
      batch->transferToKernel();
    } else if (replyResult != -ENOENT) {
      XLOGF(ERR, "virtual readdirplus reply failed: ino {}, offset {}, error {}", ino, off, -replyResult);
    }
    co_return;
  }

  // a real dir: entries are materialized from the meta service a page at a
  // time; each offset continuation extends the same listing on the dir handle
  // rather than taking a whole-directory snapshot on the first call
  auto state = co_await ensureReaddirState(req, did, ino, userInfo, off);
  if (!state) {
    co_return;  // error already replied
  }

  // hold the handle's lock for the whole reply: a concurrent request on the same
  // handle must not append to entries while this one sizes and indexes them
  auto replyLock = co_await state->mutex.co_scoped_lock();

  auto rem = size;
  auto buf = std::make_unique<char[]>(size);
  auto p = buf.get();

  const auto &entries = state->entries;

  // how many readdirplus entries from `from` fit a reply of `size` bytes
  auto fit = [&](size_t from) {
    size_t end = from;
    int64_t cursize = 0;
    while (end < entries.size()) {
      auto entsize = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET_DIRENTPLUS + entries[end].name.size());
      if (cursize + entsize >= size) break;
      cursize += entsize;
      end++;
    }
    return end;
  };

  // the lock held above makes the slice stable: nothing appends while we size
  // and index it
  size_t last = fit(off);

  const auto &config = d.userConfig.getConfig(userInfo);
  const auto attrTimeout = config.attr_timeout();
  const auto entryTimeout = config.entry_timeout();
  const auto symlinkTimeout = config.symlink_timeout();
  auto remainingTimeout = [&](size_t index, SteadyTime now) {
    return state->remainingEntryTimeout(index, entries[index].isSymlink() ? symlinkTimeout : entryTimeout, now);
  };

  std::vector<std::optional<Inode>> realInodes(last - off);
  std::vector<InodeId> queryIds;
  std::vector<size_t> queryIndexes;
  queryIds.reserve(realInodes.size());
  queryIndexes.reserve(realInodes.size());
  auto timestamp = SteadyClock::now();
  for (size_t i = off; i < last; i++) {
    if (entries[i].id.isVirt()) {
      realInodes[i - off] = virtDirInode;
    } else if (remainingTimeout(i, timestamp) > 0) {
      // Fetching the old inode cannot revalidate an expired name from this handle.
      queryIds.push_back(entries[i].id);
      queryIndexes.push_back(i - off);
    }
  }
  if (!queryIds.empty()) {
    auto queryRet = co_await withRequestInfo(req, d.metaClient->batchStat(userInfo, std::move(queryIds)));
    if (queryRet.hasError()) {
      handle_error(req, queryRet);
      co_return;
    }
    if (queryRet->size() != queryIndexes.size()) {
      XLOGF(DFATAL, "batchStat returned {} results for {} ids", queryRet->size(), queryIndexes.size());
      fuse_reply_err(req, EIO);
      co_return;
    }
    for (size_t i = 0; i < queryIndexes.size(); ++i) {
      realInodes[queryIndexes[i]] = std::move((*queryRet)[i]);
    }
  }

  std::vector<fuse_entry_param> replies(realInodes.size());
  std::vector<bool> credited(realInodes.size(), false);
  for (size_t i = off; i < last; i++) {
    auto idx = i - off;
    auto &e = replies[idx];
    const auto &ent = entries[i];
    if (realInodes[idx] && (!realInodes[idx]->isSpecial() || d.kernelChecksPermission)) {
      init_entry(&e, realInodes[idx]->isSymlink() ? symlinkTimeout : attrTimeout, 0);
      co_await add_named_entry(*realInodes[idx], &e, timestamp, ent.name);
      credited[idx] = e.ino && !ent.id.isVirt();
    } else {
      // Expired names, missing inodes and special files a mount can't guard (see handleLookup)
      // publish neither attributes nor lookup credit.
      e.attr.st_ino = linux_ino(ent.id);
      e.attr.st_mode = entryTypeMode(ent);
    }
  }

  // Entry registration can suspend. Age every name only after it finishes, then
  // encode and reply without another suspension. Return expired credits afterwards.
  auto replyTime = SteadyClock::now();
  bool fits = true;
  for (size_t i = off; i < last; i++) {
    auto &e = replies[i - off];
    const auto &ent = entries[i];
    state->applyEntryTimeout(i, ent.isSymlink() ? symlinkTimeout : entryTimeout, replyTime, e);
    auto entsize = fuse_add_direntry_plus(req, p, rem, ent.name.c_str(), &e, i + 1 + kOffsetBegin);
    if (entsize > rem) {
      fits = false;
      break;
    }
    p += entsize;
    rem -= entsize;
  }

  int replyResult = -EIO;
  if (fits) {
    replyResult = fuse_reply_buf(req, buf.get(), size - rem);
  } else {
    XLOGF(DFATAL, "pre-sized real readdirplus page does not fit");
    fuse_reply_err(req, EIO);
  }
  // A nonzero nodeid transfers its reserved lookup credit only on successful delivery.
  // req has been freed by libfuse; cleanup only accesses the retained page and inode table.
  for (size_t i = off; i < last; i++) {
    auto idx = i - off;
    if (credited[idx] && (replyResult != 0 || replies[idx].ino == 0)) {
      co_await remove_entry(entries[i].id, 1);
    }
  }
}

#ifndef FUSE_READ_ONLY
CoTask<void> AsyncFuse::handleSetxattr(fuse_req_t req,
                                       fuse_ino_t fino,
                                       const std::string cname,
                                       std::vector<char> cvalue,
                                       int /* flags */) {
  auto ino = real_ino(fino);
  auto name = folly::StringPiece(cname);
  auto value = folly::StringPiece(cvalue.data(), cvalue.size());

  XLOGF(OP_LOG_LEVEL, "hf3fs_setxattr(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("setxattr", getRequestContext(req).uid);

  // only support hf3fs.xxx
  if (!name.startsWith("hf3fs.")) {
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }

  if (ino.isVirt()) {  // not supported on virtual inodes
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }
  auto pi = co_await inodeOf(ino);
  if (!pi) {
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }
  auto inode = pi->inode.load()->inode;

  if (name == "hf3fs.blob_dir") {
    // Directory type is fixed at creation; the marker cannot be assigned or removed.
    fuse_reply_err(req, EPERM);
    co_return;
  }

  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }
  if (name == "hf3fs.lock" && inode.isDirectory()) {
    static std::map<std::string, meta::LockDirectoryReq::LockAction, std::less<>> map{
        {"try_lock", meta::LockDirectoryReq::LockAction::TryLock},
        {"preempt_lock", meta::LockDirectoryReq::LockAction::PreemptLock},
        {"unlock", meta::LockDirectoryReq::LockAction::UnLock},
        {"clear", meta::LockDirectoryReq::LockAction::Clear}};
    auto vstr = value.str();
    if (map.contains(std::string(vstr))) {
      auto result = co_await withRequestInfo(req, d.metaClient->lockDirectory(userInfo, ino, map[vstr]));
      if (!result) {
        handle_error(req, result);
        co_return;
      } else {
        fuse_reply_err(req, 0);
        co_return;
      }
    } else {
      XLOGF(ERR, "invalid value {} for hf3fs.lock, support: try_lock, preempt_lock, unlock, clear!", value);
      fuse_reply_err(req, EINVAL);
      co_return;
    }
  } else if (name == "hf3fs.physical_size" && inode.isFile()) {
    auto vstr = value.str();
    auto physicalSize = uint64_t(0);
    auto r = scn::scan(vstr, "{:i}", physicalSize);
    if (!r) {
      fuse_reply_err(req, EINVAL);
      co_return;
    }
    auto result = co_await withRequestInfo(req, d.metaClient->setPhysicalSize(userInfo, ino, physicalSize));
    if (!result) {
      handle_error(req, result);
      co_return;
    } else {
      fuse_reply_err(req, 0);
      co_return;
    }
  } else {
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }
}
#endif

CoTask<void> AsyncFuse::handleGetxattr(fuse_req_t req, fuse_ino_t fino, const std::string cname, size_t size) {
  auto ino = real_ino(fino);
  auto name = folly::StringPiece(cname);

  XLOGF(OP_LOG_LEVEL, "hf3fs_getxattr(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("getxattr", getRequestContext(req).uid);

  if (ino.isVirt()) {  // not supported on virtual inodes
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }
  auto pi = co_await inodeOf(ino);
  if (!pi) {
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }
  auto inode = pi->inode.load()->inode;
  if (inode.isSymlink()) {
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }

  auto userInfo = d.requestUserInfo(req);
  auto value = std::optional<std::string>();
  if (name == "hf3fs.blob_dir" && inode.isBlobDir()) {
    // This immutable metadata property is visible even when blob content is disabled.
    value = "1";
  } else if (name == "hf3fs.lock" && inode.isDirectory()) {
    auto stat = co_await withRequestInfo(req, d.metaClient->stat(userInfo, ino, std::nullopt, false));
    if (!stat) {
      handle_error(req, stat);
      co_return;
    }
    if (!stat->isDirectory() || !stat->asDirectory().lock) {
      fuse_reply_err(req, ENODATA);
      co_return;
    }
    value = serde::toJsonString(*stat->asDirectory().lock);
  } else if (name == "hf3fs.physical_size" && inode.isFile()) {
    auto stat = co_await withRequestInfo(req, d.metaClient->stat(userInfo, ino, std::nullopt, false));
    if (!stat) {
      handle_error(req, stat);
      co_return;
    }
    if (!stat->isFile() || !stat->asFile().physicalSize) {
      fuse_reply_err(req, ENODATA);
      co_return;
    }
    value = fmt::format("{}", *stat->asFile().physicalSize);
  }

  if (!value) {
    fuse_reply_err(req, ENODATA);
    co_return;
  }

  if (!size) {
    fuse_reply_xattr(req, value->size());
  } else if (size < value->size()) {
    fuse_reply_err(req, ERANGE);
  } else {
    fuse_reply_buf(req, value->c_str(), value->size());
  }
}

CoTask<void> AsyncFuse::handleListxattr(fuse_req_t req, fuse_ino_t fino, size_t size) {
  auto ino = real_ino(fino);
  XLOGF(OP_LOG_LEVEL, "hf3fs_listxattr(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("listxattr", getRequestContext(req).uid);

  if (ino.isVirt()) {  // not supported on virtual inodes
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }
  auto pi = co_await inodeOf(ino);
  if (!pi) {
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }
  auto inode = pi->inode.load()->inode;
  if (inode.isSymlink()) {
    fuse_reply_err(req, ENOTSUP);
    co_return;
  }

  auto userInfo = d.requestUserInfo(req);
  std::set<std::string> set;
  if (inode.isDirectory()) {
    auto stat = co_await withRequestInfo(req, d.metaClient->stat(userInfo, ino, std::nullopt, false));
    if (!stat) {
      handle_error(req, stat);
      co_return;
    }
    if (stat->isBlobDir()) {
      set.insert("hf3fs.blob_dir");
    }
    if (stat->asDirectory().lock) {
      set.insert("hf3fs.lock");
    }
  }

  auto bytes = std::accumulate(set.begin(), set.end(), 0ull, [](auto val, auto &key) { return val + key.size() + 1; });
  if (!size) {
    fuse_reply_xattr(req, bytes);
    co_return;
  } else if (size < bytes) {
    fuse_reply_err(req, ERANGE);
    co_return;
  }

  std::vector<char> buffer;
  buffer.reserve(bytes);
  for (const auto &key : set) {
    buffer.insert(buffer.end(), key.begin(), key.end());
    buffer.push_back('\0');
  }
  XLOGF_IF(FATAL, buffer.size() != bytes, "{} != {}", buffer.size(), bytes);
  fuse_reply_buf(req, buffer.data(), buffer.size());
}

#ifndef FUSE_READ_ONLY
CoTask<void> AsyncFuse::handleRemovexattr(fuse_req_t req, fuse_ino_t fino, const std::string cname) {
  auto ino = real_ino(fino);
  auto name = folly::StringPiece(cname);
  XLOGF(OP_LOG_LEVEL, "hf3fs_removexattr(ino={}, pid={})", ino, fuse_req_ctx(req)->pid);
  record("removexattr", getRequestContext(req).uid);

  if (ino.isVirt()) {
    // ENOTSUP for blob entries (`cp -a` silently skips ENOTSUP but reports
    // EPERM), EPERM for the rest of the virtual tree (unchanged behavior)
    fuse_reply_err(req, ino.isBlobEntry() ? ENOTSUP : EPERM);
    co_return;
  }
  auto pi = co_await inodeOf(ino);
  if (!pi) {
    fuse_reply_err(req, EPERM);
    co_return;
  }
  auto inode = pi->inode.load()->inode;
  if (inode.isSymlink()) {
    fuse_reply_err(req, EPERM);
    co_return;
  }

  if (name == "hf3fs.blob_dir") {
    fuse_reply_err(req, EPERM);
    co_return;
  }

  auto userInfo = d.requestUserInfo(req);
  if (d.userConfig.readonly(userInfo)) {
    fuse_reply_err(req, EROFS);
    co_return;
  }
  if (name == "hf3fs.lock") {
    if (!inode.isDirectory()) {
      fuse_reply_err(req, ENOTDIR);
      co_return;
    }
    auto result =
        co_await withRequestInfo(req,
                                 d.metaClient->lockDirectory(userInfo, ino, meta::LockDirectoryReq::LockAction::Clear));
    if (!result) {
      handle_error(req, result);
      co_return;
    } else {
      fuse_reply_err(req, 0);
      co_return;
    }
  }
  if (name == "hf3fs.physical_size") {
    auto result = co_await withRequestInfo(req, d.metaClient->setPhysicalSize(userInfo, ino, std::nullopt));
    if (!result) {
      handle_error(req, result);
      co_return;
    } else {
      fuse_reply_err(req, 0);
      co_return;
    }
  } else {
    fuse_reply_err(req, EPERM);
    co_return;
  }
}
#endif

}  // namespace hf3fs::fuse
