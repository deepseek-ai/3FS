#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <folly/MPMCQueue.h>
#include <folly/Math.h>
#include <folly/Synchronized.h>
#include <folly/Utility.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/experimental/coro/SharedMutex.h>
#include <folly/fibers/Semaphore.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <sys/types.h>
#include <thread>
#include <utility>

#include "common/utils/BackgroundRunner.h"
#include "common/utils/CoroSynchronized.h"
#include "common/utils/CoroutinesPool.h"
#include "common/utils/Result.h"
#include "common/utils/Semaphore.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#define FUSE_USE_VERSION 312
#define OP_LOG_LEVEL DBG

#include <folly/concurrency/AtomicSharedPtr.h>

#include "AtimeReportThrottle.h"
#include "BlobDir.h"
#include "DirectRead.h"
#include "FuseConfig.h"
#include "FuseNotifier.h"
#include "FuseRequestContext.h"
#include "InodeIoGate.h"
#include "IoRing.h"
#include "IoRingDoorbell.h"
#include "IovTable.h"
#include "MetadataRequestObserver.h"
#include "PioV.h"
#include "ReadSessionRegistry.h"
#include "SessionlessSuffixes.h"
#include "UserConfig.h"
#include "UserOpens.h"
#include "client/meta/MetaClientImpl.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "client/storage/StorageClient.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Utils.h"
#include "fuse/virt/VirtNode.h"
#include "fuse_lowlevel.h"

namespace hf3fs::fuse {
using flat::Gid;
using flat::Uid;
using flat::UserInfo;
using lib::agent::PioV;
using meta::Acl;
using meta::Directory;
using meta::DirEntry;
using meta::Inode;
using meta::InodeData;
using meta::InodeId;
using meta::Permission;
using storage::client::IOBuffer;

// Expected rejections and permanent errors cannot recover by resubmitting the
// same sync. Cancellation/interruption can recover under a fresh request context.
inline bool shouldRetrySyncInBackground(const Status &error) {
  switch (error.code()) {
    case MetaCode::kRequestCanceled:
    case StatusCode::kInterrupted:
    case StatusCode::kNotEnoughMemory:
    case StatusCode::kQueueFull:
      return true;
    case StorageClientCode::kInvalidArg:
    case StorageClientCode::kBadConfig:
    case StorageClientCode::kProtocolMismatch:
    case RPCCode::kInvalidAddr:
    case RPCCode::kInvalidMessageType:
    case RPCCode::kRequestIsEmpty:
    case RPCCode::kVerifyRequestFailed:
    case RPCCode::kInvalidServiceID:
    case RPCCode::kInvalidServiceName:
      return false;
    default:
      return !meta::ErrorHandling::success(error) && meta::ErrorHandling::retryable(error);
  }
}

// closeV2 hands every retryable failure to the background closer, which then only ends the session.
// The mount owns the length and write time from then on, also for errors the sync rule rejects.
inline bool shouldOwnFailedClose(const Status &error) {
  return shouldRetrySyncInBackground(error) || meta::ErrorHandling::retryable(error);
}

struct InodeWriteBuf {
  std::vector<uint8_t> buf;
  std::unique_ptr<storage::client::IOBuffer> memh;
  off_t off{0};
  size_t len{0};
  // Writes whose head went out with a full buffer and whose tail is still here. They stay in flight for direct
  // reads until the buffer is written out or dropped.
  uint64_t pendingFinish{0};
};

// A flush of the write buffer. Its data are acknowledged up to ackedEnd: the end of the buffer, except in a write's
// copy loop, where a full buffer ends with part of the write being copied (fullFlushAckedEnd).
struct BufferFlush {
  uint64_t ackedEnd;
  // The caller drops the buffer if the flush fails, rather than keeping it for a retry.
  bool dropOnFailure;
  // InodeWriteBuf::pendingFinish, finished once the buffer is written out or dropped.
  uint64_t pendingFinish = 0;
  // Set by flushBuf: the truncate version the data were written at.
  uint64_t truncateVer = 0;
};

// The acknowledged end of a full buffer flushed in the copy loop of the write starting at writeOff: the earlier writes
// it holds end where this one starts. 0 when the buffer starts with this write, so nothing is recorded.
inline uint64_t fullFlushAckedEnd(off_t bufferOff, off_t writeOff) {
  return bufferOff < writeOff ? (uint64_t)writeOff : 0;
}

struct InodeWithTime {
  Inode inode;
  hf3fs::SteadyTime inodeUpdateTime;

  InodeWithTime(const Inode &inode, const hf3fs::SteadyTime &time)
      : inode(inode),
        inodeUpdateTime(time) {}
};

// Counts the write pattern lazy EOF pays for: appends confirmed by fdatasync that leave the
// EOF in its chunk. Meta commits nothing for such a DataSync of a lazy file; any other one
// writes the inode as usual, and readers pay a tail probe for as long as a file is lazy.
struct SmallAppendDetector {
  // `acked` is the length a DataSync reply acknowledged. An unchanged length and a small
  // append that happens to cross a chunk boundary say nothing about the pattern.
  void observe(const meta::Layout &layout, meta::VersionedLength acked) {
    const auto chunkSize = layout.chunkSize.u64();
    if (chunkSize == 0) return;  // Meta keeps no anchor without chunks
    const auto prev = std::exchange(last, acked);
    if (!prev) return;
    if (prev->truncateVer != acked.truncateVer || acked.length < prev->length ||
        acked.length - prev->length >= chunkSize) {
      streak = 0;
    } else if (acked.length > prev->length && layout.tailChunk(acked.length) == layout.tailChunk(prev->length)) {
      ++streak;
    }
  }

  std::optional<meta::VersionedLength> last;  // acknowledged by the previous DataSync
  uint64_t streak = 0;                        // such appends in a row, see auto_lazy_eof_min_appends
};

// The last error that dropped acknowledged buffered writes. The failed flush returns it only to the request that
// triggered it, which may belong to another process. Every file open at that time therefore reports it too, like
// errseq_t in Linux. Calls are serialized by RcInode::wbMtx, except count().
class DroppedWriteError {
 public:
  uint64_t count() const { return count_.load(std::memory_order_acquire); }

  void record(const Status &error) {
    error_ = error;
    count_.fetch_add(1, std::memory_order_acq_rel);
  }

  // The error, if one was recorded after `seen`.
  std::optional<Status> check(uint64_t seen) const {
    if (seen == count()) return std::nullopt;
    return error_;
  }

  // For a request other than the one that failed: not its EINTR or EACCES.
  static int toErrno(const Status &error) { return StatusCode::toErrno(error.code()) == ENOSPC ? ENOSPC : EIO; }

 private:
  std::atomic<uint64_t> count_{0};
  Status error_{StatusCode::kOK};
};

struct RcInode {
  struct DynamicAttr {
    uint64_t written = 0;
    uint64_t synced = 0;      // complete metadata acknowledgement, including periodic sync
    uint64_t dataSynced = 0;  // explicit length confirmation; times may still be pending
    uint64_t fsynced = 0;     // complete explicit sync/flush/close/truncate acknowledgement
    flat::Uid writer = flat::Uid(0);
    flat::Gid writerGid = flat::Gid(0);

    uint32_t dynStripe = 1;  // dynamic stripe

    // Metadata-confirmed length at the newest observed truncate version. Keep
    // this pair even when RPC issue-time ordering rejects the full inode snapshot.
    meta::VersionedLength confirmedLength{0, 0};
    std::optional<meta::VersionedLength> hintLength;  // local hint length
    // End of the writes acknowledged by this mount, including buffered data dropped after a failed flush. Unlike the
    // hint, a failed write keeps it: the kernel's i_size already covers it.
    meta::VersionedLength ackedEnd{0, 0};
    // End of the acknowledged writes copied into the write buffer.
    meta::VersionedLength bufferedAckedEnd{0, 0};
    std::optional<UtcTime> mtime;  // local write time
    uint64_t mtimeWritten = 0;     // generation that produced mtime; unchanged by zero-byte writes
    // Writes up to this generation completed before a successful utimens that set mtime: that utimens
    // stands for their mtime; later length changes advance ctime only.
    uint64_t neutralUpTo = 0;
    SmallAppendDetector smallAppends;

    // writeTime is the write's time event: a zero-byte write has none, a failed one may have
    // changed data and has one.
    void finishWrite(const flat::UserInfo &user,
                     uint64_t version,
                     uint64_t offset,
                     ssize_t ret,
                     std::optional<UtcTime> writeTime = std::nullopt) {
      std::optional<meta::VersionedLength> end;
      if (ret >= 0) {
        end = meta::VersionedLength{ret ? offset + ret : 0, version};
      }
      finishWrite(user, end, writeTime);
    }

    // end: the acknowledged end the write proves, or nullopt if it failed.
    void finishWrite(const flat::UserInfo &user,
                     std::optional<meta::VersionedLength> end,
                     std::optional<UtcTime> writeTime) {
      if (user.uid || user.gid) {
        writer = user.uid;
        writerGid = user.gid;
      }
      ++written;
      hintLength = meta::VersionedLength::mergeHint(hintLength, end);
      if (end) {
        ackedEnd = joinVersionedLength(ackedEnd, *end);
      }
      if (writeTime) {
        mtime = writeTime;
        mtimeWritten = written;
      }
    }

    uint64_t zeroFillBound() const { return fuse::zeroFillBound(confirmedLength, ackedEnd); }

    // The file length in attribute replies. The kernel's i_size already covers this mount's acknowledged writes,
    // buffered ones included; a reply with the metadata length alone would shrink it, and O_APPEND would then
    // overwrite them.
    uint64_t attrReplyLength() const {
      auto length = zeroFillBound();
      if (bufferedAckedEnd.truncateVer == confirmedLength.truncateVer) {
        length = std::max(length, bufferedAckedEnd.length);
      }
      return length;
    }

    // A failed truncate that may have changed data keeps the write time it sent.
    bool finishTruncateFailure(const flat::UserInfo &user, bool dataMayHaveChanged, UtcTime truncateTime) {
      if (!dataMayHaveChanged) return false;
      finishWrite(user, 0, 0, -1, truncateTime);
      return true;
    }

    // A successful utimens absorbs only time events completed before its captured generation.
    void absorbWrites(uint64_t absorbedUpTo) {
      if (mtimeWritten <= absorbedUpTo) mtime.reset();
      if (absorbedUpTo > synced) neutralUpTo = std::max(neutralUpTo, absorbedUpTo);
    }

    // A commit without a write time whose absorbed writes are not in meta yet.
    bool timeNeutral() const { return !mtime && synced < neutralUpTo; }

    // Normally project the two timestamps independently, keeping meta's ctime out of write mtime.
    // Match meta's recovery predicate using the unrounded sample; display rounding must not turn
    // an equal/newer sample into an apparent rollback. Projection itself adds no tick and is idempotent.
    void mergeTimes(Inode &out, Duration timeGranularity) const {
      if (mtime.has_value()) {
        auto t = mtime->castGranularity(timeGranularity);
        // Short-circuiting on mtime > ctime also makes ctime + 1us safe from overflow.
        if (out.mtime > out.ctime && std::max(out.ctime + 1_us, *mtime) < out.mtime) {
          // The real commit advances ctime by 1us; a provisional view may still equal old ctime.
          out.data().mtime = std::max(out.ctime, t);
        } else {
          out.data().mtime = std::max(out.mtime, t);
        }
        out.data().ctime = std::max(out.ctime, t);
      }
    }

    // Confirmed metadata lengths are ordered by version, then by length.
    // Unlike write hints, a newer version may safely discard an older length.
    meta::VersionedLength mergeConfirmedLength(meta::VersionedLength length) const {
      if (confirmedLength.truncateVer > length.truncateVer) {
        return confirmedLength;
      }
      if (confirmedLength.truncateVer == length.truncateVer) {
        length.length = std::max(length.length, confirmedLength.length);
      }
      return length;
    }

    // committed indicates a write-time event was sent; syncver identifies its captured generation.
    void update(const Inode &inode,
                uint64_t syncver = 0,
                bool fsync = false,
                std::optional<UtcTime> committed = std::nullopt) {
      if (!inode.isFile()) {
        return;
      }

      synced = std::max(synced, syncver);
      confirmedLength = mergeConfirmedLength(inode.asFile().getVersionedLength());
      if (written == synced) {
        mtime.reset();
        // All completed writes are reflected in meta. Keep an empty hint at the
        // current version so later writes and fsync/close can reuse it after truncate.
        hintLength = meta::VersionedLength{0, confirmedLength.truncateVer};
      } else if (committed && mtimeWritten <= syncver) {
        // The reply committed this time event. Later zero-byte writes do not keep it pending;
        // a newer data write does, even if it happened to receive the same timestamp.
        mtime.reset();
      }
      if (fsync) {
        fsynced = std::max(fsynced, syncver);
        dataSynced = std::max(dataSynced, syncver);
      }
      dynStripe = inode.asFile().dynStripe;
    }

    void updateDataSync(const Inode &inode, uint64_t syncver, bool timesCommitted, std::optional<UtcTime> committed) {
      // A length-only reply must not consume the pending time event or mark full sync clean.
      update(inode, timesCommitted ? syncver : 0, timesCommitted, timesCommitted ? committed : std::nullopt);
      dataSynced = std::max(dataSynced, syncver);
      if (inode.isFile()) smallAppends.observe(inode.asFile().layout, inode.asFile().getVersionedLength());
    }
  };

  // Local policy set by HF3FS_IOC_ENABLE_LAZY_EOF, not the persistent File::Flags::kLazyEof
  // state. Full sync may clear the remote state without revoking this file's next DataSync
  // preference. `auto_lazy_eof` selects the same policy from DynamicAttr::smallAppends.
  std::atomic<bool> allowLazyEof{false};
  // The name last seen for this inode matches `sessionless_write.suffixes`.
  std::atomic<bool> sessionlessName{false};
  folly::atomic_shared_ptr<InodeWithTime> inode;
  // Lookup references. Incremented under the shared inodes lock; decremented and tested for
  // removal only under the exclusive one.
  std::atomic<int> refcount;
  std::atomic<int> opened;
  // The opens that authorize usrbio rings to do IO on this file, one per FileHandle.
  UserOpens userOpens;
  AtimeReportThrottle readAtime;

  InodeIoGate ioGate;
  folly::coro::Mutex wbMtx;
  // Held from reading the local write time until its sync/close/truncate/utimes reply is applied, so
  // a write time is committed once and nothing commits while utimes is in flight. Lock order: ioGate,
  // wbMtx, syncMtx, dynamicAttr.
  folly::coro::Mutex syncMtx;
  std::shared_ptr<InodeWriteBuf> writeBuf;
  //  folly::atomic_shared_ptr<InodeWriteBuf> writeBuf;
  DroppedWriteError droppedWriteError;

  CoroSynchronized<DynamicAttr> dynamicAttr;
  folly::coro::Mutex extendStripeLock;
  DirectReadState directRead;

  RcInode(Inode inode, int refcount, SteadyTime timestamp)
      : inode(std::make_shared<InodeWithTime>(inode, timestamp)),
        refcount(refcount),
        extendStripeLock() {}

  // Both read paths sample at most once per interval, even without a collector,
  // for sync/close piggybacking. Only the sampling CAS winner loads the inode
  // snapshot and attempts report admission; hot reads do not write shared state.
  std::optional<AtimeReportThrottle::ReportClaim> recordReadAndTryReportAtime(ssize_t bytes,
                                                                              const FuseConfig &config,
                                                                              UtcTime accessedAt) {
    if (bytes <= 0) {
      return std::nullopt;
    }
    const auto threshold = config.relatime_threshold();
    if (!readAtime.recordRead(accessedAt, std::min(threshold, 10_min))) {
      return std::nullopt;
    }
    if (!config.meta().atime_collector().enable()) {
      return std::nullopt;
    }
    // Together these checks compare against max(atime, mtime, ctime, last report).
    if (!inode.load()->inode.needsAtimeUpdate(accessedAt, threshold)) {
      return std::nullopt;
    }
    return readAtime.tryReport(accessedAt, threshold);
  }

  CoTask<void> updateDynamicAttr() {
    auto snapshot = inode.load();
    co_await update(snapshot->inode);
  }

  CoTask<uint64_t> getTruncateVer() { co_return (co_await dynamicAttr.coSharedLock())->confirmedLength.truncateVer; }

  // Store a meta-returned inode snapshot into the local cache, keeping the cache monotonic by RPC
  // issue time. `issuedAt` must be captured *before* the meta RPC is issued, so that a reply from
  // an earlier-issued RPC never overwrites the reply of a later-issued one (their completion order
  // is not guaranteed). DynamicAttr separately retains versioned confirmed lengths so a rejected
  // snapshot cannot discard the length needed by the read-path hole clamp.
  void storeInodeSnapshot(const Inode &snapshot, SteadyTime issuedAt) {
    auto next = std::make_shared<InodeWithTime>(snapshot, issuedAt);
    auto cur = inode.load();
    while (cur->inodeUpdateTime <= issuedAt) {
      if (inode.compare_exchange_weak(cur, next)) {
        return;
      }
    }
  }

  // The file length this client can locally prove to exist: cached and confirmed metadata lengths
  // merged with the local write hint, all guarded by truncate version. Returns 0 for non-files.
  CoTask<uint64_t> knownLength() {
    auto snapshot = inode.load();
    if (!snapshot->inode.isFile()) {
      co_return 0;
    }
    auto vl = snapshot->inode.asFile().getVersionedLength();
    auto guard = co_await dynamicAttr.coSharedLock();
    auto length = guard->mergeConfirmedLength(vl);
    if (guard->hintLength.has_value() && guard->hintLength->truncateVer == length.truncateVer) {
      length.length = std::max(length.length, guard->hintLength->length);
    }
    co_return length.length;
  }

  // Merge locally tracked dirty attributes (mtime and the write hint length) into a freshly
  // stat-ed inode, as a local alternative to a meta sync (merge_on_stat mode). atime is left to
  // the server stat result, reflecting the collector/server relatime policy. The hint length is only recorded after
  // the covering storage writes are acked (finishWrite), so like knownLength() it is a provable
  // length, guarded by truncate version. Confirmed metadata is merged even without dirty writes:
  // the stat reply may predate an already completed sync/truncate. Unsynced writes still require
  // a known hint, either at the current version or covered by the confirmed length; otherwise
  // the caller must fall back to a real meta sync.
  CoTask<bool> mergeStat(Inode &out, Duration timeGranularity) {
    if (!out.isFile()) {
      co_return true;
    }
    auto guard = co_await dynamicAttr.coSharedLock();
    guard->mergeTimes(out, timeGranularity);
    auto length = guard->mergeConfirmedLength(out.asFile().getVersionedLength());
    if (guard->synced < guard->written) {
      if (!guard->hintLength.has_value()) {
        co_return false;
      }
      const auto &hint = *guard->hintLength;
      if (hint.truncateVer == length.truncateVer) {
        length.length = std::max(length.length, hint.length);
      } else if (hint.truncateVer > length.truncateVer || hint.length > length.length) {
        // An older-version write may have landed after truncate. Only known
        // metadata covering it can avoid a query; a future-version hint also
        // requires fresh metadata before its length can be trusted.
        co_return false;
      }
    }
    out.asFile().setVersionedLength(length);
    co_return true;
  }

  // Finish a stat fallback from a real sync reply. A later successful sync or
  // truncate may already have confirmed newer metadata, but newer dirty writes
  // must not force this stat to chase another generation or clear their hints.
  CoTask<void> mergeConfirmedStat(Inode &out) {
    if (!out.isFile()) {
      co_return;
    }
    auto guard = co_await dynamicAttr.coSharedLock();
    out.asFile().setVersionedLength(guard->mergeConfirmedLength(out.asFile().getVersionedLength()));
  }

  // Every attribute reply of a file publishes the uncommitted write time too, floored to the FUSE
  // time_granularity; committed times keep the meta precision.
  CoTask<void> mergeLocalTimes(Inode &out, Duration timeGranularity) {
    if (!out.isFile()) {
      co_return;
    }
    (co_await dynamicAttr.coSharedLock())->mergeTimes(out, timeGranularity);
  }

  // The caller holds the dynamicAttr exclusive lock, after changing the confirmed length or the acknowledged end.
  void publishBound(const DynamicAttr &attr) { directRead.publish(attr.zeroFillBound()); }

  // The caller holds the dynamicAttr exclusive lock. Records a finished write: a successful one proves end, a failed
  // one (no end) keeps the acknowledged end. dropped: the acknowledged end of buffered data dropped after a failed
  // flush. The write counts as finished only once the bound covers it, together with finishedTails, the writes whose
  // tails the written-out or dropped buffer held.
  void finishWriteLocked(DynamicAttr &attr,
                         const flat::UserInfo &user,
                         WriteTicket ticket,
                         std::optional<meta::VersionedLength> end,
                         std::optional<meta::VersionedLength> dropped,
                         uint64_t finishedTails,
                         std::optional<UtcTime> writeTime) {
    attr.finishWrite(user, end, writeTime);
    if (dropped) {
      attr.ackedEnd = joinVersionedLength(attr.ackedEnd, *dropped);
    }
    publishBound(attr);
    ticket.finish();
    directRead.finishWrites(finishedTails);
  }

  // Returns the file length for an attribute reply of the inode, from the same exclusive section.
  CoTask<uint64_t> update(const Inode &inode,
                          uint64_t syncver = 0,
                          bool fsync = false,
                          std::optional<UtcTime> committed = std::nullopt) {
    if (!inode.isFile()) {
      co_return 0;
    } else {
      auto guard = co_await dynamicAttr.coLock();
      guard->update(inode, syncver, fsync, committed);
      publishBound(*guard);
      co_return guard->attrReplyLength();
    }
  }

  // Like update(), for a DataSync reply.
  CoTask<uint64_t> updateDataSync(const Inode &inode,
                                  uint64_t syncver,
                                  bool timesCommitted,
                                  std::optional<UtcTime> committed) {
    if (!inode.isFile()) {
      co_return 0;
    }
    auto guard = co_await dynamicAttr.coLock();
    guard->updateDataSync(inode, syncver, timesCommitted, committed);
    publishBound(*guard);
    co_return guard->attrReplyLength();
  }

  // Turn a meta reply into an attribute reply: update() with it, then give it the reply length and the local write
  // time, in one exclusive section. A successful utimens that set mtime first absorbs the writes up to absorbedUpTo.
  CoTask<void> updateForReply(Inode &out,
                              Duration timeGranularity,
                              std::optional<uint64_t> absorbedUpTo = std::nullopt) {
    if (!out.isFile()) {
      co_return;
    }
    auto guard = co_await dynamicAttr.coLock();
    if (absorbedUpTo) {
      guard->absorbWrites(*absorbedUpTo);
    }
    guard->update(out);
    publishBound(*guard);
    out.asFile().length = guard->attrReplyLength();
    guard->mergeTimes(out, timeGranularity);
  }

  CoTask<void> updateOnOpen(const Inode &snapshot, SteadyTime issuedAt, uint64_t writever, bool truncated) {
    // A later-issued ordinary open may observe metadata before an in-flight
    // sync commits. Publishing that snapshot would block the sync's confirmed
    // length after it clears the write hint. Only O_TRUNC publishes open results.
    if (truncated) {
      co_await update(snapshot, writever, true);
      storeInodeSnapshot(snapshot, issuedAt);
    }
  }

  CoTask<bool> clearDirtyIfClean(CoroSynchronized<std::set<InodeId>> &dirty) {
    // Serialize with both buffered appends and completion-time dirty insertion.
    auto bufferLock = co_await wbMtx.co_scoped_lock();
    if (writeBuf && writeBuf->len) co_return false;
    auto attrs = co_await dynamicAttr.coSharedLock();
    if (attrs->written != attrs->synced) co_return false;
    (co_await dirty.coLock())->erase(inode.load()->inode.id);
    co_return true;
  }

  // The ticket carries the truncate version and is counted as a started write until finishWrite.
  CoTryTask<WriteTicket> beginWrite(flat::UserInfo userInfo,
                                    meta::client::MetaClient &meta,
                                    uint64_t offset,
                                    uint64_t length);

  // ret: bytes written, or negative if the write failed. A buffer flush passes its BufferFlush and whether all of the
  // buffer reached storage; a failed one passes the bytes written before the failure. An empty ticket stands for a
  // buffer flush that failed before beginWrite returned.
  CoTask<void> finishWrite(flat::UserInfo userInfo,
                           WriteTicket ticket,
                           uint64_t offset,
                           ssize_t ret,
                           const BufferFlush *buffer = nullptr,
                           bool flushed = true);
  CoTask<void> finishTruncateFailure(flat::UserInfo userInfo, bool dataMayHaveChanged, UtcTime truncateTime);
};

struct FileHandle {
  std::shared_ptr<RcInode> rcinode;
  bool oDirect;
  std::unique_ptr<meta::client::WriteLease> writeLease{};
  // engaged iff this open is on a virtual file (rcinode is null then): the
  // per-open state minted by the serving node's open/create hook
  std::unique_ptr<VirtFileHandle> virt;
  ReadSessionRegistry::Pin readSession{};
  // Opened with FOPEN_DIRECT_IO: reads skip the page cache even without O_DIRECT, and the kernel does not trim them
  // to i_size.
  bool fopenDirectIo = false;
  // This open in rcinode->userOpens.
  std::shared_ptr<void> userOpen{};
  // droppedWriteError.count() at open, or at the last fsync that returned the error. close does not update it: other
  // fds, maybe in another process, share the open file.
  uint64_t droppedWriteErrorSeen = rcinode ? rcinode->droppedWriteError.count() : 0;
};

struct DirHandle {
  size_t dirId;
  pid_t pid;
  bool iovDir;
  // start time of the opening process, to tell apart reused pids; 0 if unknown
  uint64_t pidStartTime = 0;

  // Address for stateful virtual directory open/release hooks.
  meta::InodeId ino{};

  // virtual dirs only: the listing snapshot taken on the first
  // readdir/readdirplus, paged through by offset continuations of either op;
  // dies with the handle. real dirs use the maps in FuseClients instead.
  // atomic because the kernel may issue concurrent getdents64 on one fd (the
  // FUSE thread pool runs them in parallel): set once via compare-exchange in
  // ensureVirtEntries, readers page an owning copy of the pointer
  folly::atomic_shared_ptr<std::vector<VirtEntry>> virtEntries;

  bool knownIovOwner() const { return iovDir && pid > 0 && pidStartTime != 0; }
};

// Streaming listing state of a real directory, grown page by page on demand.
//
// The kernel pages a single getdents64 through offset continuations and may
// issue several concurrently on one fd, replaying an offset it already asked
// for. entries is therefore append-only and never rewritten: entry i is pinned
// by "the i-th entry the meta service returned", so replaying an offset always
// yields the same sequence. nextCursor resumes the meta listing after the last
// entry materialized into entries; exhausted marks that the meta service has no
// more pages. A handle only materializes another page once a caller asks for an
// offset past what is already there.
//
// The root's virtDir entry is not paged: it is fixed, so it is seeded at index 0
// when the state is created and reported by the first reply.
struct ReaddirState {
  struct Page {
    size_t end;  // exclusive entry index
    SteadyTime issuedAt;
  };

  // materialized entries, in listing order; index 0 is the root's seeded
  // virtDir entry, the rest follow the meta listing order
  std::vector<DirEntry> entries;
  std::vector<Page> pages;
  // cursor to resume from; empty means "start from the beginning"
  std::string nextCursor;
  // meta service has no more pages to hand out
  bool exhausted = false;
  // whether this listing pages (true) or was pulled whole before its first
  // reply (false, the old behaviour). Sampled when the state is created, so a
  // hot update cannot change the behaviour of a listing half-way through it.
  bool incremental = true;
  // serializes page materialization *and* reply construction: a concurrent
  // extension must not append to entries while another request indexes them
  // (different handles stay independent)
  folly::coro::Mutex mutex;

  void appendPage(std::vector<DirEntry> page, SteadyTime issuedAt) {
    if (page.empty()) return;
    for (auto &entry : page) {
      entries.push_back(std::move(entry));
    }
    pages.push_back({entries.size(), issuedAt});
  }

  void reset(size_t keep) {
    entries.resize(std::min(keep, entries.size()));
    pages.clear();
    nextCursor.clear();
    exhausted = false;
  }

  double remainingEntryTimeout(size_t index, double timeout, SteadyTime now) const {
    if (index >= entries.size() || entries[index].id.isVirt()) return 0;
    auto page = std::upper_bound(pages.begin(), pages.end(), index, [](size_t index, const Page &page) {
      return index < page.end;
    });
    if (page == pages.end()) return 0;
    // A later batchStat by inode does not validate the original name binding.
    auto age = std::max(0.0, std::chrono::duration<double>(now - page->issuedAt).count());
    return std::max(0.0, timeout - age);
  }

  void applyEntryTimeout(size_t index, double timeout, SteadyTime now, fuse_entry_param &entry) const {
    if (!entry.ino || entries[index].id.isVirt()) return;
    entry.entry_timeout = remainingEntryTimeout(index, timeout, now);
    if (entry.entry_timeout == 0) {
      entry.ino = 0;
      entry.attr_timeout = 0;
    }
  }
};

struct FuseClients {
  FuseClients();
  ~FuseClients();

  Result<Void> init(const flat::AppInfo &appInfo,
                    const String &mountPoint,
                    const String &tokenFile,
                    FuseConfig &fuseConfig);
  void stop();
  void stopFuseNotifications();

  UserInfo requestUserInfo(fuse_req_t req) const {
    auto ctx = rootUserMapping.map(*fuse_req_ctx(req));
    return UserInfo(Uid(ctx.uid), Gid(ctx.gid), fuseToken);
  }

  CoTask<void> ioRingWorker(int i);
  void watch(std::stop_token stop);
  // waits on the doorbells of rings registered by fd
  void watchDoorbells(std::stop_token stop);
  // claims and enqueues the submitted IOs of every ring; true if it found any
  bool scanIoRings();
  bool shouldMergeJobs() const {
    auto backlog = config->io_job_merge_min_backlog();
    return backlog > 0 && iojq->size() >= (size_t)backlog;
  }

  CoTask<void> expireMetadataObservation();
  CoTask<void> periodicSyncScan();
  CoTask<void> periodicSync(InodeId inodeId);
  CoTask<void> reportReadSessions();

  // directory liveness for open/create/commit: a fresh timestamp
  // skips stat, otherwise query by inode id without rechecking the open-time
  // ACL. ENOENT/tombstone invalidates the positive cache; any error fails only
  // this operation. No session registry or broadcast. Kernel lookup/getattr
  // also populates the cache, always using the stat request's start time.
  CoTryTask<void> ensureBlobDirAlive(meta::InodeId dir, const flat::UserInfo &ui);
  // Shared first-read/getattr query: conditionally publish attributes/existence,
  // preserving newer local events, and notify affected inodes outside the lock.
  CoTryTask<std::optional<blobdir::BlobDirectory::BlobAttr>> statBlobAttrs(const flat::UserInfo &ui,
                                                                           const BlobNameEntry &entry);
  // Kernel GETATTR revalidates normal inodes; open checks absent/invalid hints.
  CoTryTask<BlobAttrs> getBlobAttrs(const BlobInode &inode, const flat::UserInfo &ui, bool revalidate = false);

  // Refresh retained virtual directories; command attrs pick up their parent
  // ACL lazily. No dependency on the real inode remaining materialized.
  void updateBlobDirAcl(const meta::Inode &dir, SteadyTime requestedAt);

  // the effective blob dir gate: the
  // config switch AND the negotiated ATOMIC_O_TRUNC capability - the replace
  // activation protocol only reads open flags, so without atomic O_TRUNC the
  // feature must stay off entirely (a stripped O_TRUNC would silently turn
  // replacements into rejected plain writes)
  bool blobDirActive() const {
    return config && config->blob_dir().enable() && atomicOTruncEnabled.load(std::memory_order_relaxed) &&
           !writebackCacheEnabled.load(std::memory_order_relaxed);
  }

  // Report incompatible enable requests at mount negotiation and config updates.
  // The effective gate above still checks the negotiated capabilities on every use.
  void warnIfBlobDirInactive() const;

  // Normally trust default_permissions, including the caller's supplementary groups.
  // The kernel sees the original credentials, so check the mapped identity here
  // using UID and primary GID (supplementary groups are unavailable in the daemon).
  Result<Void> checkBlobAcl(const meta::Acl &acl, const flat::UserInfo &user, meta::AccessType type) const {
    if (kernelChecksPermission && !rootUserMapping.isMappedIdentity(user.uid.toUnderType(), user.gid.toUnderType())) {
      return Void{};
    }
    return acl.checkPermission(user, type);
  }

  std::unique_ptr<net::Client> client;
  std::shared_ptr<client::MgmtdClientForClient> mgmtdClient;
  std::shared_ptr<storage::client::StorageClient> storageClient;
  std::shared_ptr<meta::client::MetaClient> metaClient;

  std::string fuseToken;
  RootUserMapping rootUserMapping;
  std::string fuseMount;
  Path fuseMountpoint;
  std::optional<Path> fuseRemountPref;
  std::atomic<bool> memsetBeforeRead = false;
  int maxIdleThreads = 0;
  int maxThreads = 0;
  bool cloneFd = false;
  bool enableWritebackCache = false;
  bool enableParallelDirops = false;
  // Tri-state atomic_o_trunc knob: nullopt = keep libfuse default; true/false = force.
  std::optional<bool> enableAtomicOTrunc = std::nullopt;
  // the ATOMIC_O_TRUNC capability actually negotiated at mount time
  // (handleInit): kernel support AND not forced off - a blobDirActive() input
  std::atomic<bool> atomicOTruncEnabled = false;
  // Per-fd direct_io does not disable inode metadata writeback. Blob commits
  // require FLUSH and authoritative daemon attributes, so exclude this capability
  // even when blob_dir.enable is turned on after mount initialization.
  std::atomic<bool> writebackCacheEnabled = false;
  // Config updates may arrive before FUSE_INIT; diagnose capabilities only after
  // negotiation has published both flags above.
  std::atomic<bool> fuseCapabilitiesNegotiated = false;
  // Whether the kernel supports expire-only dentry invalidation (FUSE_EXPIRE_ONLY,
  // protocol >= 7.38). Probed once in handleInit() at mount time, read by the
  // notifier threads.
  std::atomic<bool> supportExpireEntry = false;
  // whether the mount carries default_permissions, i.e. the kernel enforces
  // permission checks itself; set once in fuseMainLoop() before the mount,
  // read by checkBlobAcl()
  bool kernelChecksPermission = false;

  folly::Synchronized<SessionlessSuffixes> sessionlessSuffixes;
  std::unique_ptr<ConfigCallbackGuard> onFuseConfigUpdated;

  std::unordered_map<InodeId, std::shared_ptr<RcInode>> inodes = {
      {InodeId::root(), std::make_shared<RcInode>(Inode{}, 2, SteadyClock::now())}};
  folly::coro::SharedMutexFair inodesMutex;
  ReadSessionRegistry readSessions;

  // incremental listing state of open real directories, keyed by dir handle id
  // and dropped in releasedir. Entries are materialized a page at a time as
  // readdir/readdirplus advance, instead of listing the whole directory up
  // front, so opening a huge directory no longer waits for every meta page.
  //
  // held by shared_ptr because ReaddirState owns a coroutine mutex and so is
  // neither movable nor copyable, and because a coroutine may keep advancing a
  // listing after releasedir dropped it from the map; the shared_ptr keeps the
  // object alive until that coroutine is done with it.
  std::unordered_map<uint64_t, std::shared_ptr<ReaddirState>> readdirResults;
  folly::coro::Mutex readdirResultsMutex;

  std::atomic_uint64_t dirHandle{0};

  // open handles of the iovs virtual dir per process, keyed by (tgid, process start time).
  // iovs owned by a process are swept only when its last handle is released, so extra
  // opendir()+closedir() of the dir doesn't destroy the iovs of a live owner
  std::mutex iovDirOpensMutex;
  std::map<std::pair<pid_t, uint64_t>, int> iovDirOpens;

  std::shared_ptr<net::RDMABufPool> bufPool;
  // Large write payloads, apart from bufPool: payload buffers are held while their writes are queued.
  std::shared_ptr<net::RDMABufPool> writeBufPool;
  // At most half of the libfuse threads wait for a writeBufPool buffer, leaving the rest for reads and metadata.
  std::unique_ptr<folly::fibers::Semaphore> writePoolWaitLimit;

  // blob directory support: the
  // storage-protocol facade (over the normal IO path's storage client) and
  // the name-slot binding table shared by the two blob virt nodes
  std::shared_ptr<blobdir::BlobDirectory> blobDir;
  BlobDirTable blobTable;

  fuse_session *se = nullptr;
  std::shared_ptr<IoRingPollSession> pollSession;

  std::atomic<std::chrono::nanoseconds> jitter;

  IovTable iovs;
  IoRingTable iors;
  IoRingDoorbells doorbells;
  std::unique_ptr<BoundedQueue<IoRingJob>> iojq;  // job queue
  std::vector<std::jthread> ioWatches;
  std::vector<folly::SemiFuture<Void>> ioWorkerFutures;
  folly::CancellationSource cancelIos;

  UserConfig userConfig;

  CoroSynchronized<std::set<InodeId>> dirtyInodes;
  // Inodes whose failed close left the length and write time to this mount. remove_entry keeps their
  // RcInode, and periodic sync retries them, also when disabled, until their writes are committed or
  // an error rules out every retry. Lock order: inodesMutex before pendingCommits.
  CoroSynchronized<std::set<InodeId>> pendingCommits;
  std::atomic<InodeId> lastSynced;
  // stop() joins the runner before either observation member is destroyed.
  std::optional<MetadataRequestObserver> metadataRequestObserver;
  monitor::ValueRecorder metadataObserverMemoryBytes{"fuse.metadata_observer.memory_bytes", std::nullopt, false};
  std::unique_ptr<BackgroundRunner> periodicSyncRunner;
  std::unique_ptr<CoroutinesPool<InodeId>> periodicSyncWorker;

  FuseNotifier notifier;
  const FuseConfig *config;
};
}  // namespace hf3fs::fuse
