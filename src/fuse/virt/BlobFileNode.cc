#include "fuse/virt/BlobFileNode.h"

#include <cstring>
#include <fcntl.h>
#include <folly/logging/xlog.h>

#include "common/monitor/Recorder.h"
#include "common/utils/StatusCode.h"
#include "fuse/AsyncFuse.h"
#include "fuse/BlobDir.h"
#include "lib/api/fuse.h"

namespace hf3fs::fuse {
namespace {
FuseClients &d = AsyncFuse::getFuseClientsInstance();

// FUSE-only put rejections and abort/release events. Write and commit results,
// including supersession, are recorded by the blob directory client.
void countPutEvent(std::string_view event) {
  static monitor::CountRecorder commitFailed{"fuse.blob.commit_failed"};
  commitFailed.addSample(1, {{monitor::TagKey::kTag, std::string(event)}});
}
}  // namespace

CoTryTask<VirtAttrs> BlobFileNode::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  auto inode = d.blobTable.get(ino);
  if (!inode) co_return makeError(MetaCode::kNotFound, "blob inode not bound");
  auto cached = co_await d.getBlobAttrs(*inode, ui, /*revalidate=*/true);
  CO_RETURN_ON_ERROR(cached);
  auto attrs = blobEntryAttrs(*inode, *cached->attr);
  attrs.attrTimeout = cached->publication == BlobInode::Publication::Pending || cached->needsRefresh
                          ? std::optional<double>(0)
                          : d.config->blob_dir().attr_timeout();
  co_return attrs;
}

CoTask<void> BlobFileNode::forget(meta::InodeId ino, uint64_t n) {
  d.blobTable.release(ino, n);
  co_return;
}

CoTryTask<std::unique_ptr<VirtFileHandle>> BlobFileNode::open(meta::InodeId ino, int flags, const meta::UserInfo &ui) {
  auto inode = d.blobTable.get(ino);
  if (!inode) co_return makeError(MetaCode::kNotFound, "blob inode not bound");
  auto cached = d.blobTable.attrs(*inode);
  if (cached.publication != BlobInode::Publication::Normal)
    co_return makeError(MetaCode::kNotFound, "private blob session cannot be reopened");
  const auto &entry = *inode->entry;

  // A write open declares whole-blob replacement; O_RDWR also reads its own put.
  auto accmode = flags & O_ACCMODE;
  if (accmode == O_RDONLY) {
    if (flags & O_TRUNC) {
      // ambiguous, refused rather than silently ignored
      co_return makeError(MetaCode::kNoPermission, "O_RDONLY|O_TRUNC on a blob entry");
    }
    CO_RETURN_ON_ERROR(d.checkBlobAcl(*entry.dirAcl.lock(), ui, meta::AccessType::EXEC));
    CO_RETURN_ON_ERROR(co_await d.getBlobAttrs(*inode, ui));
    auto reader = std::make_unique<blobdir::BlobDirectory::ReadSession>(
        [entry = inode->entry] { return d.blobTable.readHint(*entry); },
        inode->entry->versions,
        d.config->blob_dir().revalidate_on_first_read());
    auto handle = std::make_unique<BlobVirtFileHandle>(inode, nullptr, ui, std::move(reader));
    d.blobTable.openHandle(ino);
    co_return handle;
  }
  if ((accmode == O_WRONLY || accmode == O_RDWR) && (flags & O_TRUNC) && !(flags & O_APPEND)) {
    // whole-blob replacement: the session activates on the open flags alone
    // (ATOMIC_O_TRUNC required); replace authority = directory write
    // authority, same footing as the mode synthesis
    auto acl = *entry.dirAcl.lock();
    CO_RETURN_ON_ERROR(d.checkBlobAcl(acl, ui, meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC)));
    // on-demand directory liveness: a put session only starts within a
    // fresh confirmation window - front-loads a deleted directory to open()
    // instead of a minutes-later commit failure
    CO_RETURN_ON_ERROR(co_await d.ensureBlobDirAlive(entry.dirId, ui));
    // the open-pinned generation seeds the commit's first CAS attempt (a stale pin —
    // the blob rebound since lookup — costs one conflicted round trip at commit)
    const bool enableCommitMarker = d.config->blob_dir().enable_commit_marker();
    auto session = co_await d.blobDir->beginPut(ui,
                                                entry.dirId,
                                                entry.layout,
                                                entry.name,
                                                blobdir::BlobDirectory::PutMode::kReplace,
                                                cached.attr,
                                                enableCommitMarker,
                                                *entry.putDataLayout.lock());
    CO_RETURN_ON_ERROR(session);
    auto ctx =
        std::make_unique<BlobPutContext>(std::move(*session), BlobPutContext::Origin::ReplaceOpen, enableCommitMarker);
    countBlobSessions(1);
    auto handle = std::make_unique<BlobVirtFileHandle>(inode, std::move(ctx), ui);
    d.blobTable.openHandle(ino);
    co_return handle;
  }
  // No append or in-place rewrite: a write open must declare replacement.
  co_return makeError(MetaCode::kNoPermission, "blobs are put-only whole objects");
}

CoTryTask<uint64_t> BlobFileNode::read(VirtFileHandle &fh,
                                       uint64_t off,
                                       uint8_t *data,
                                       uint64_t len,
                                       storage::client::IOBuffer *buffer) {
  auto &h = static_cast<BlobVirtFileHandle &>(fh);
  const auto &entry = *h.inode->entry;
  blobdir::BlobDirectory::BlobAttr attr{0, Uuid::zero(), {}, {}};
  if (h.put) {
    auto &ctx = *h.put;
    auto lock = co_await ctx.mtx.co_scoped_lock();
    if (ctx.finalizing) {
      // Like write(), never wait for commit while holding a pool buffer: commit
      // may need that same pool for staging. The caller can retry after fsync.
      co_return makeError(MetaCode::kNoPermission, "blob put session finalizing");
    }
    if (ctx.poison) {
      co_return makeError(*ctx.poison);
    }
    if (ctx.sealed()) {
      CO_RETURN_ON_ERROR(ctx.syncResult(true));
      attr = ctx.session.attr();
      // A private reader needs only its own stale flag, created on its first read.
      if (!h.putReadVersion) h.putReadVersion = std::make_shared<blobdir::ReadVersion>(attr.version());
    } else if (ctx.emptyPublished && !ctx.owner) {
      co_return 0;
    } else {
      co_return co_await ctx.session.read(off, data, len, buffer);
    }
  }
  auto stat = [&]() { return d.statBlobAttrs(h.ui, entry); };
  auto res = h.put ? co_await d.blobDir->readBlob(h.ui,
                                                  entry.dirId,
                                                  entry.layout,
                                                  entry.name,
                                                  attr,
                                                  off,
                                                  data,
                                                  len,
                                                  buffer,
                                                  {},
                                                  h.putReadVersion)
                   : co_await h.reader
                         ->read(*d.blobDir, h.ui, entry.dirId, entry.layout, entry.name, off, data, len, buffer, stat);
  // Map only the final error: ReadSession must see StaleVersion to recover a
  // stale first read, regardless of the application's errno compatibility mode.
  if (res.hasError() &&
      (blobdir::BlobDirectory::isNotFound(res.error().code()) ||
       (res.error().code() == StorageClientCode::kStaleVersion && d.config->blob_dir().estale_as_enoent()))) {
    co_return makeError(MetaCode::kNotFound, "pinned blob generation gone");
  }
  co_return res;
}

CoTryTask<uint64_t> BlobFileNode::write(VirtFileHandle &fh,
                                        uint64_t off,
                                        const uint8_t *data,
                                        uint64_t len,
                                        storage::client::IOBuffer *buffer,
                                        uint64_t lockOwner) {
  auto &h = static_cast<BlobVirtFileHandle &>(fh);
  if (!h.put) {
    co_return makeError(MetaCode::kNoPermission, "blob fd is read-only");
  }
  auto &ctx = *h.put;
  auto lock = co_await ctx.mtx.co_scoped_lock();
  if (ctx.sealed() || ctx.finalizing) {
    // a seal is final (cf. F_SEAL_WRITE): committed, failed or abandoned. A
    // running commit rejects too: the write raced the owner's flush past the
    // commit point — same outcome as queueing behind the seal, just sooner.
    co_return makeError(MetaCode::kNoPermission, "blob put session sealed");
  }
  if (ctx.poison.has_value()) {
    co_return makeError(*ctx.poison);
  }
  // session ownership: the first write's lock_owner owns the session -
  // fork changes it, exec keeps it, threads share it. Writes from anyone else
  // are rejected so a forked child cannot stir into the owner's data stream.
  if (!ctx.owner.has_value()) {
    ctx.owner = lockOwner;
    ctx.firstWriteBoottime = boottimeNow();
    if (ctx.emptyPublished) {
      // The empty generation is immutable. Continue this open with a new UUID
      // and let an exclusive creator replace only E or recreate an absent name.
      const auto mode = ctx.session.mode() == blobdir::BlobDirectory::PutMode::kFailIfExists
                            ? blobdir::BlobDirectory::PutMode::kReplaceIfMatchOrCreate
                            : blobdir::BlobDirectory::PutMode::kReplace;
      // The published empty generation is the predecessor; keep its data layout.
      auto empty = ctx.session.attr();
      auto dataLayout = empty.dataLayout;
      auto session = co_await d.blobDir->beginPut(h.ui,
                                                  h.inode->entry->dirId,
                                                  h.inode->entry->layout,
                                                  h.inode->entry->name,
                                                  mode,
                                                  std::move(empty),
                                                  ctx.enableCommitMarker,
                                                  std::move(dataLayout));
      if (session.hasError()) {
        ctx.poison = session.error();
        countPutEvent("failed");
        co_return makeError(*ctx.poison);
      }
      ctx.session = std::move(*session);
    }
  } else if (*ctx.owner != lockOwner) {
    co_return makeError(MetaCode::kNoPermission, "not the blob put session owner");
  }
  if (boottimeNow() - ctx.firstWriteBoottime > d.config->blob_dir().max_put_duration()) {
    // over the age cap: poison so the commit point seals failed too
    ctx.poison = Status(MetaCode::kOperationTimeout, "blob put exceeded max_put_duration");
    countPutEvent("overage");
    co_return makeError(*ctx.poison);
  }
  auto res = co_await ctx.session.write(off, const_cast<uint8_t *>(data), len, buffer);
  if (res.hasError()) {
    // any failed write poisons the session: nothing gets committed after a
    // transport error, the close reports it
    ctx.poison = res.error();
    co_return makeError(res.error());
  }
  co_return len;
}

namespace {
using CommitResult = blobdir::BlobDirectory::PutSession::CommitResult;
using Published = blobdir::BlobDirectory::PutSession::Published;

// Exactly one runner owns the session until this seal. No caller may publish a
// success for an aborting fsync: syncResult() distinguishes it from close success.
CoTryTask<void> sealPut(BlobPutContext &ctx, Result<Void> result, bool aborted = false) {
  {
    auto lock = co_await ctx.mtx.co_scoped_lock();
    ctx.finalResult = result;
    ctx.aborted = aborted;
    ctx.finalizing = false;
  }
  // post() may resume waiters inline; the result is immutable before waking them.
  ctx.finalDone.post();
  countBlobSessions(-1);
  co_return result;
}

CoTryTask<void> abortAndSeal(BlobVirtFileHandle &h) {
  auto &ctx = *h.put;
  auto result = co_await ctx.session.abort();
  if (ctx.poison) {
    result = makeError(*ctx.poison);
  }
  // Only an unpublished private binding is revoked; published E survives an aborted W.
  d.blobTable.revokePrivate(*h.inode);
  if (!result.hasError()) {
    countPutEvent("manual_abort");
  }
  co_return co_await sealPut(ctx, result, true);
}

// The commit point: liveness-check, storage commit, cache publication.
// Data commits run with the session mutex RELEASED, exclusive by ctx.finalizing
// (set by the one runner in sync()): writes and other syncs stay out of the session,
// so the fields read here (poison, firstWriteBoottime) are frozen — and
// a commit stalled on storage or on the staging pool never holds the lock the
// fd's write path needs (the pool/mutex deadlock, BlobDir.h). AUTO zero-write
// commits instead hold the mutex: no staging is needed, and writes must wait
// rather than lose the race to a seal. The caller decides whether to seal.
CoTryTask<CommitResult> commitPut(BlobVirtFileHandle &h) {
  auto &ctx = *h.put;
  const auto &entry = *h.inode->entry;

  // The liveness/deadline gate, run twice: once here to fail fast before the
  // session's data phase, and once by the session itself right before the
  // first index write (PreIndexCheck) — hole materialization and the
  // staging-pool wait can outlast the freshness window checked at entry, and
  // an index must never land in a directory namespace that was rmdir'd and
  // GC'd meanwhile.
  auto gate = [&]() -> CoTryTask<void> {
    if (ctx.firstWriteBoottime.count() != 0 &&
        boottimeNow() - ctx.firstWriteBoottime > d.config->blob_dir().max_put_duration()) {
      co_return makeError(MetaCode::kOperationTimeout, "blob put exceeded max_put_duration");
    }
    // the directory liveness window: puts bypass meta, so a commit
    // only proceeds within a fresh confirmation; expired -> re-stat
    // synchronously under the opener's credential (any error refuses the
    // commit - never race a concurrent rmdir)
    co_return co_await d.ensureBlobDirAlive(entry.dirId, h.ui);
  };
  if (ctx.poison.has_value()) {
    co_await ctx.session.abort();
    co_return makeError(*ctx.poison);
  }
  if (auto alive = co_await gate(); alive.hasError()) {
    // This rejection happens before the client commit recorder starts. The
    // client's PreIndexCheck invocation of the same gate records its own errors.
    const auto &error = alive.error();
    std::string_view event = "failed";
    if (error.code() == MetaCode::kNotFound) {
      event = "dir_gone";
    } else if (error.code() == MetaCode::kOperationTimeout && ctx.firstWriteBoottime.count() != 0 &&
               boottimeNow() - ctx.firstWriteBoottime > d.config->blob_dir().max_put_duration()) {
      event = "overage";
    }
    countPutEvent(event);
    co_await ctx.session.abort();
    co_return makeError(std::move(alive.error()));
  }

  // Register normal-inode writers before publication to share read invalidation.
  // Private writers neither register here nor receive another vino's stale state.
  if (ctx.origin == BlobPutContext::Origin::ReplaceOpen)
    h.putReadVersion = entry.versions->get(blobdir::BlobVersion{ctx.session.putUuid()});
  const auto startedAt = d.blobTable.observation();
  auto res = co_await ctx.session.commit(gate);
  if (res.hasError()) {
    // the session handled its own scene (definite failures cleaned up,
    // uncertain outcomes preserved for the scrub set-diff). O_EXCL losing
    // the conditional index write surfaces as EEXIST on close; a
    // gate refusal at the commit point keeps its dir_gone/overage face.
    if (blobdir::BlobDirectory::isAlreadyExists(res.error().code())) {
      co_return makeError(MetaCode::kExists, "blob already exists");
    }
    co_return makeError(res.error());
  }

  if (auto *superseded = std::get_if<blobdir::BlobDirectory::PutSession::Superseded>(&*res)) {
    d.blobTable.commitSuperseded(*h.inode, superseded->observedBefore);
    co_return std::move(*res);
  }

  d.blobTable.commitPublished(*h.inode, ctx.session.attr(), startedAt);
  co_return std::move(*res);
}

CoTryTask<void> sealCommit(BlobVirtFileHandle &h, Result<CommitResult> result) {
  auto &ctx = *h.put;
  if (result.hasError()) {
    co_return co_await sealPut(ctx, makeError(result.error()));
  }
  co_return co_await sealPut(ctx, Void{});
}
}  // namespace

CoTryTask<void> BlobFileNode::sync(VirtFileHandle &fh, bool isFsync, uint64_t lockOwner) {
  auto &h = static_cast<BlobVirtFileHandle &>(fh);
  if (!h.put) {
    // the kernel flushes every close, read fds included: no-op success
    co_return Void{};
  }
  auto &ctx = *h.put;
  auto lock = co_await ctx.mtx.co_scoped_lock();
  if (ctx.sealed()) {
    co_return ctx.syncResult(isFsync);
  }
  if (ctx.finalizing) {
    // Another flush/fsync owns commit or abort with the lock released. Wait
    // for its terminal result; an fsync losing to abort must fail.
    lock.unlock();
    co_await ctx.finalDone;
    co_return ctx.syncResult(isFsync);
  }
  if (!isFsync) {
    if (!ctx.owner.has_value()) {
      if (ctx.manualCommit || ctx.emptyPublished) {
        co_return Void{};
      }
      if (d.userConfig.readonly(h.ui)) {
        co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
      }
      // Keep the mutex while publishing the empty generation. This path uses
      // no staging buffer; concurrent writes wait and may continue afterwards.
      auto result = co_await commitPut(h);
      if (!result.hasError() && (ctx.session.mode() == blobdir::BlobDirectory::PutMode::kReplace ||
                                 std::holds_alternative<Published>(*result))) {
        ctx.emptyPublished = true;
        co_return Void{};
      }
      // Any failed empty commit seals the handle and replays its error on later syncs.
      ctx.finalizing = true;
      lock.unlock();
      co_return co_await sealCommit(h, std::move(result));
    }
    // Once writing has started, only the owner's close may end the session.
    if (*ctx.owner != lockOwner) {
      co_return Void{};
    }
  }
  if (d.userConfig.readonly(h.ui)) {
    co_return makeError(StatusCode::kReadOnlyMode, "fuse mounted read-only");
  }
  const bool abort = !isFsync && ctx.manualCommit;
  // Owner flush, or any fsync: fsync is an explicit persistence request and
  // needs no ownership - a zero-write fsync commits an empty blob (or seals
  // its earlier publication). Become the runner and
  // release the lock: from here to the seal, `finalizing` alone fences the
  // session (writes reject, syncs wait, release cannot arrive before our
  // reply), and the mutex is free for the whole commit — its storage RPCs and
  // staging-pool wait must not block the fd's write path (BlobDir.h).
  ctx.finalizing = true;
  lock.unlock();
  if (ctx.emptyPublished && !ctx.owner.has_value()) {
    co_return co_await sealPut(ctx, Void{});
  }
  if (abort) {
    co_return co_await abortAndSeal(h);
  }
  co_return co_await sealCommit(h, co_await commitPut(h));
}

CoTryTask<void> BlobFileNode::ioctl(VirtFileHandle &fh, unsigned int cmd, std::span<const char> input) {
  auto &h = static_cast<BlobVirtFileHandle &>(fh);
  if (cmd != lib::fuse::HF3FS_IOC_BLOB_SET_COMMIT_MODE || !h.put) {
    co_return makeError(StatusCode::kNotSupported, "ioctl requires a blob put handle");
  }
  if (input.size() != sizeof(uint32_t)) {
    co_return makeError(StatusCode::kInvalidArg, "blob commit mode requires uint32_t");
  }
  uint32_t mode;
  std::memcpy(&mode, input.data(), sizeof(mode));
  co_return co_await h.put->setCommitMode(mode);
}

CoTask<void> BlobFileNode::release(meta::InodeId ino, VirtFileHandle &fh) {
  auto &h = static_cast<BlobVirtFileHandle &>(fh);
  if (h.put) {
    auto &ctx = *h.put;
    bool abandon = false;
    bool zeroWrite = false;
    {
      auto lock = co_await ctx.mtx.co_scoped_lock();
      if (ctx.finalizing) {
        // cannot happen: the kernel orders RELEASE after every flush/fsync reply
        // on the open file, and the runner replies only after the seal. If it
        // does, wait the commit out — the handle must outlive the runner, and a
        // running commit is never aborted.
        XLOGF(DFATAL, "BUG: blob put release with finalization in flight");
        lock.unlock();
        co_await ctx.finalDone;
      } else if (!ctx.sealed()) {
        if (ctx.emptyPublished && !ctx.owner.has_value()) {
          ctx.finalizing = true;
          lock.unlock();
          co_await sealPut(ctx, Void{});
        } else if (ctx.manualCommit) {
          ctx.finalizing = true;
          lock.unlock();
          co_await abortAndSeal(h);
        } else {
          // A normal AUTO flush publishes an empty blob or seals the owner's
          // data. If FLUSH was skipped, unreferenced
          // data remains for scrub and is surfaced by the abandoned counter.
          ctx.finalResult = makeError(MetaCode::kNotFound, "blob put abandoned at close");
          zeroWrite = !ctx.owner.has_value();
          abandon = true;
        }
      }
    }
    if (abandon) {
      XLOGF_IF(CRITICAL, !zeroWrite, "blob put session with data abandoned at release (flush never came)");
      countBlobSessions(-1);
      countPutEvent(zeroWrite ? "abandoned_empty" : "abandoned");
    }
  }
  d.blobTable.closeHandle(ino);
  co_return;
}

CoTryTask<VirtAttrs> BlobFileNode::setattr(meta::InodeId ino,
                                           const struct stat &attr,
                                           int toSet,
                                           const meta::UserInfo &ui) {
  (void)attr;
  (void)ui;
  auto inode = d.blobTable.get(ino);
  if (!inode) {
    co_return makeError(MetaCode::kNotFound, "blob entry not bound");
  }
  if (toSet & FUSE_SET_ATTR_SIZE) {
    // truncate/ftruncate never drive blob sessions: O_TRUNC in the open flags
    // is the only activation protocol - supporting ftruncate would
    // reintroduce the lazily-armed session state this design removed
    co_return makeError(MetaCode::kNoPermission, "no truncate on blob entries");
  }
  if (!d.config->blob_dir().noop_setattr()) {
    co_return makeError(MetaCode::kNoPermission, "setattr disabled on blob entries");
  }
  // Keep the same existence, revalidation and private-attribute rules as getattr.
  co_return co_await getattr(ino, ui);
}

}  // namespace hf3fs::fuse
