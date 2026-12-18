#include "BatchOperation.h"

#include <algorithm>
#include <atomic>
#include <boost/iterator/transform_iterator.hpp>
#include <cassert>
#include <fcntl.h>
#include <folly/Likely.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/logging/xlog.h>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/OptionalUtils.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/components/Distributor.h"
#include "meta/components/GcManager.h"
#include "meta/event/Event.h"
#include "meta/store/ClientTime.h"
#include "meta/store/Inode.h"
#include "meta/store/Operation.h"
#include "meta/store/ops/CreateReplay.h"
#include "meta/store/ops/SetAttr.h"

#define CO_RETURN_ON_TXN_ERROR(result)                                                           \
  do {                                                                                           \
    auto &&_r = result;                                                                          \
    if (_r.hasError() && StatusCode::typeOf(_r.error().code()) == StatusCodeType::Transaction) { \
      CO_RETURN_ERROR(_r);                                                                       \
    }                                                                                            \
  } while (0)

namespace hf3fs::meta::server {
namespace {
monitor::CountRecorder batchCnt("meta_server.batch_op_size");

template <typename Req>
ResultCache::Key resultCacheKey(const Req &req) {
  constexpr auto method = std::is_same_v<Req, SyncReq> ? ResultCache::Method::Sync : ResultCache::Method::Close;
  return {req.client.uuid, req.uuid, method, req.inode, req.user.uid};
}

// Ordinary writes advance mtime and ctime independently. mtime ahead of ctime is only a hint,
// not proof of an explicit timestamp's origin, especially for legacy inode states. Recover only
// when the ctime-based candidate is strictly lower; otherwise still advance mtime for this write.
bool applyWriteTime(Inode &inode, std::optional<UtcTime> sample) {
  if (!sample) {
    return false;
  }
  auto oldMtime = inode.mtime;
  auto oldCtime = inode.ctime;
  SetAttr::advanceAuto(inode.ctime, *sample);
  if (oldMtime > oldCtime && inode.ctime < oldMtime) {
    inode.mtime = inode.ctime;
  } else {
    SetAttr::advanceAuto(inode.mtime, *sample);
  }
  return true;
}
}  // namespace
extern monitor::CountRecorder openWrite;

/** BatchedOp */
std::optional<Inode> BatchedOp::replayCachedResults() {
  std::optional<Inode> last;
  size_t replayed = 0;
  auto replay = [&](auto &waiters) {
    for (auto &ref : waiters) {
      auto &waiter = ref.get();
      using Req = std::decay_t<decltype(waiter.req)>;
      if (!mayHaveCachedResult(waiter.req)) continue;
      bool timesCommitted = true;
      if (auto cached = meta_.getResultCache().get(resultCacheKey(waiter.req), std::nullopt, &timesCommitted)) {
        using Rsp = std::conditional_t<std::is_same_v<Req, SyncReq>, SyncRsp, CloseRsp>;
        if (!last) last = *cached;
        waiter.result = Rsp(std::move(*cached));
        if constexpr (std::is_same_v<Req, SyncReq>) waiter.result.value()->timesCommitted = timesCommitted;
        waiter.replayed = true;
        ++replayed;
      }
    }
  };
  replay(syncs_);
  replay(closes_);
  return replayed == numReqs_ ? last : std::nullopt;
}

CoTask<std::optional<Inode>> BatchedOp::tryCachedDataSync(MetaCache &cache, kv::IKVEngine &engine) {
  if (syncs_.empty() || !closes_.empty() || !setattrs_.empty() || !creates_.empty()) co_return std::nullopt;
  for (const auto &ref : syncs_) {
    if (!ref.get().req.dataSync) co_return std::nullopt;
  }
  // From here on the batch is nothing but DataSyncs. Its cached inode lookup
  // reports the answer as meta_cache.inode_access{instance=data_sync}.
  co_return co_await cachedDataSync(cache, engine);
}

CoTask<std::optional<Inode>> BatchedOp::cachedDataSync(MetaCache &cache, kv::IKVEngine &engine) {
  LengthEvidence ev;
  for (const auto &ref : syncs_) {
    const auto &waiter = ref.get();
    if (waiter.replayed) continue;
    if (!waiter.req.valid()) co_return std::nullopt;
    ev.add(waiter.req, false);
  }

  std::optional<VersionedLength> ack;
  // Created only when the ownership check or a sampled audit needs it; both
  // then share one transaction and read version.
  std::unique_ptr<kv::IReadWriteTransaction> txn;
  auto transaction = [&]() -> kv::IReadWriteTransaction & {
    if (!txn) txn = engine.createReadWriteTransaction();
    return *txn;
  };
  auto cached = co_await cache.tryInode(
      transaction,
      inodeId_,
      [&](const Inode &cached) -> CoTask<bool> {
        if (!cached.isFile()) co_return false;
        const auto current = cached.asFile().getVersionedLength();
        for (const auto &ref : syncs_) {
          const auto &waiter = ref.get();
          if (waiter.replayed) continue;
          const auto &req = waiter.req;
          // These checks run on an unvalidated value: reject the candidate quietly
          // and let the transaction path report any actual request error.
          if (!req.checkInodeFeatures(cached) ||
              (req.lengthHint && req.lengthHint->truncateVer > current.truncateVer)) {
            co_return false;
          }
        }
        const auto hinted = hintedLength(cached, ev.hint);
        if (!hinted) co_return false;
        if (!cached.hasLazyEof()) co_return *hinted == current;
        if (!canDeferLength(cached, ev, hinted)) co_return false;
        const auto target = deferredTarget(cached, *hinted);
        if (target.length != current) co_return false;
        // A covered length is committed state: whichever server owns the inode,
        // the directory validates this copy as the last committed one, and
        // nothing is written. Acknowledging no more than the anchor is that too.
        if (target.ack == current) co_return true;
        // A lazy acknowledgement is a promise instead. It holds because the owner
        // runs the inode's batches one at a time, so whoever publishes the EOF
        // reads the chunk's tail after this request. A server that lost the inode
        // without noticing cannot rely on that order: the new owner may already
        // have read the tail. Confirm ownership at a version read after the
        // request arrived, as the transaction path does, and before the copy is
        // validated: a commit preceding that version is then published or still
        // locked at the directory, while one made between a validation and a
        // later confirmation would go unseen.
        ack = target.ack;
        auto owner = co_await distributor().checkOnServer(transaction(), inodeId_);
        co_return owner && owner->first;
      },
      MetaCache::Access{MetaCache::Caller::DataSync, syncs_.front().get().req.user.uid});
  admitCacheFill_ = cached.admit;
  auto &inode = cached.inode;
  if (!inode) co_return std::nullopt;

  // The acknowledgement is not the persisted anchor. Change only this response
  // copy; neither the cached value nor retry state may acquire it.
  if (ack) inode->asFile().setVersionedLength(*ack);
  dataSyncTimesCommitted_ = false;
  co_return std::move(inode);
}

CoTryTask<Inode> BatchedOp::run(IReadWriteTransaction &txn) {
  if (!admitCacheFill_) txn.disableCacheFill();
  txn_ = &txn;
  storedReturned_ = false;
  // Only the length path of sync/close relies on the owner running the inode's batches one at a
  // time: storage observations reused across retries and lazy EOF promises are invisible to FDB.
  // Create and setattr are guarded by the conflict ranges of what they write; for them routing
  // only coalesces requests. Ownership is confirmed at this attempt's read version without a
  // conflict range; only the commits that must not outlive the membership are fenced, see
  // mustPrecedeMembershipChange().
  std::optional<kv::Versionstamp> versionstamp;
  if (!syncs_.empty() || !closes_.empty()) {
    auto dist = co_await distributor().checkOnServer(txn, inodeId_);
    CO_RETURN_ON_ERROR(dist);
    if (!dist->first) {
      XLOGF(INFO, "inode {} not on current server, need retry", inodeId_);
      co_return makeError(MetaCode::kBusy, "inode not on server, retry");
    }
    versionstamp = dist->second;
  }

  auto inode = (co_await Inode::snapshotLoad(txn, inodeId_)).then(checkMetaFound<Inode>);
  CO_RETURN_ON_ERROR(inode);
  // What decides whether the commit is fenced, see mustPrecedeMembershipChange().
  const bool wasLazy = inode->hasLazyEof();
  const uint64_t truncateVer = inode->isFile() ? inode->asFile().truncateVer : 0;

  // State reused across retries assumes that, within one membership version, only this server's
  // batches change the length. A previous owner's unfenced commit may still land late (see
  // mustPrecedeMembershipChange()), but it only grows the length at the same truncateVer:
  // recompute from the inode then. Any other change is a bug.
  if (versionstamp && inode->isFile()) {
    const auto current = inode->asFile().getVersionedLength();
    if (versionstamp != versionstamp_) {
      currLength_ = current;
      nextLength_ = std::nullopt;
      queriedLength_ = std::nullopt;
      versionstamp_ = versionstamp;
    } else if (currLength_ != current && nextLength_ != current) {
      if (current.truncateVer != currLength_->truncateVer || current.length < currLength_->length) {
        XLOGF(DFATAL, "file {} length updated during operation, {} -> {}", inodeId_, *currLength_, current);
        co_return makeError(MetaCode::kBusy, "length updated during operation, retry");
      }
      XLOGF(WARN, "file {} grew during operation, {} -> {}, recompute", inodeId_, *currLength_, current);
      currLength_ = current;
      nextLength_ = std::nullopt;
      queriedLength_ = std::nullopt;
    }
  }

  SyncResult synced;
  if (!syncs_.empty() || !closes_.empty()) {
    auto result = co_await syncAndClose(txn, *inode);
    CO_RETURN_ON_ERROR(result);
    synced = *result;
  }
  auto dirty = synced.dirty;
  // A sessionless close may write atime alone once its sample is old enough relative to
  // the stored atime. Younger samples can ride an inode write elsewhere in this batch.
  if (synced.sessionlessAtime && *synced.sessionlessAtime - inode->atime >= config().atime().relatime_threshold()) {
    dirty |= SetAttr::updateAtime(inode->atime, synced.sessionlessAtime);
  }
  // Stage optional timestamps before setattr so explicit utimens still wins.
  // They must not themselves turn a read-only length confirmation into a write.
  const auto atime = inode->atime;
  const auto mtime = inode->mtime;
  const auto ctime = inode->ctime;
  bool optionalTimesDirty = false;
  for (auto &ref : syncs_) {
    const auto &waiter = ref.get();
    if (!waiter.replayed && !waiter.hasError() && waiter.req.dataSync) {
      optionalTimesDirty |= applySyncTimes(*inode, waiter.req);
    }
  }
  if (!setattrs_.empty()) {
    auto result = co_await setAttr(txn, *inode);
    CO_RETURN_ON_ERROR(result);
    dirty |= *result;
  }
  if (!creates_.empty()) {
    auto result = co_await create(txn, *inode);
    CO_RETURN_ON_ERROR(result);
    dirty |= *result;
  }

  dataSyncTimesCommitted_ = dirty || synced.sessionRemoved;
  if (dataSyncTimesCommitted_) {
    dirty |= optionalTimesDirty;
  } else {
    inode->atime = atime;
    inode->mtime = mtime;
    inode->ctime = ctime;
  }
  if (dirty) {
    // Explicit utimens takes precedence even if its requested atime precedes the sample.
    if (synced.sessionlessAtime && std::none_of(setattrs_.begin(), setattrs_.end(), [](const auto &ref) {
          return !ref.get().hasError() && ref.get().req.atime.has_value();
        })) {
      SetAttr::updateAtime(inode->atime, synced.sessionlessAtime);
    }
    // NOTE: add inode into read conlict set
    CO_RETURN_ON_ERROR(co_await inode->addIntoReadConflict(txn));
    CO_RETURN_ON_ERROR(co_await inode->store(txn));
  }
  if (versionstamp && mustPrecedeMembershipChange(*inode, wasLazy, truncateVer, synced.sessionRemoved)) {
    CO_RETURN_ON_ERROR(co_await Distributor::fence(txn));
  }

  // An acknowledged length is returned but not persisted.
  storedReturned_ = dirty && !synced.ack;
  if (synced.ack) inode->asFile().setVersionedLength(*synced.ack);
  co_return *inode;
}

// A previous owner's commit may land after the membership changed, while the new owner already
// runs the inode's batches. Most commits may: the conflict ranges of what they write order them,
// and the new owner's retries recompute from the inode (see run()). These must not, since what
// they would invalidate leaves no write to conflict with:
// - Clearing lazy EOF publishes a tail read, and the new owner may meanwhile acknowledge, without
//   writing, an EOF that read missed.
// - Setting lazy EOF, or removing a write session where lazy EOF is possible: the last writer's
//   close sees the sessions in a snapshot and publishes only if none remains, so either landing
//   late could leave a lazy anchor without writers. This server's lazy_eof stands in for the new
//   owner's, which leaves that gap open while their values differ (see Config::lazy_eof).
// - An advanced truncateVer could be taken by the new owner's retry for its own uncertain commit
//   (lengthUpdateVisible), which then skips a version.
bool BatchedOp::mustPrecedeMembershipChange(const Inode &inode,
                                            bool wasLazy,
                                            uint64_t truncateVer,
                                            bool sessionRemoved) const {
  if (inode.hasLazyEof() != wasLazy) return true;
  if (sessionRemoved && (wasLazy || config().lazy_eof())) return true;
  return inode.isFile() && inode.asFile().truncateVer != truncateVer;
}

/** Sync and close.
 *
 * Every batch first merges its sync/close requests into LengthEvidence, then
 * resolveLength() picks the target with these rules (cheapest first):
 *
 *   truncate     : a verified truncate proof, otherwise a full storage query.
 *                  The target of a credential holder is trusted; it clears lazy EOF.
 *                  Against a lazy anchor a target past the anchor's chunk is trusted,
 *                  and one inside it reads that chunk's tail.
 *   not lazy     : the ordinary hint rule, max(length, hint) at the current
 *                  truncateVer, otherwise a full query. A batch of DataSyncs
 *                  allowing it, with a usable hint, may turn a length increase
 *                  into a lazy anchor.
 *   lazy, defer  : such a batch never queries storage. The anchor only moves
 *                  when the hint leaves its chunk; the acknowledged length
 *                  max(anchor, hint) is returned but not persisted.
 *   lazy, other  : publish the exact EOF and clear lazy. With a hint, one point
 *                  read of the tail chunk of max(anchor, hint), never a full query;
 *                  without a hint the full length is queried.
 *
 * A lazy anchor does not outlive its writers: a batch closing the last write session
 * publishes the EOF, from the anchor chunk's tail if no request supplies a length.
 * For pure session cleanup that read is optional, since cleanup must not depend on
 * storage.
 *
 * The inode is written only if something persistent changed (times, length,
 * lazy flag, revoked credential) or a session is removed.
 */
void BatchedOp::LengthEvidence::add(const SyncReq &req, bool holdsToken) {
  writeTimed |= req.mtime.has_value();
  if (!req.updateLength) return;
  update = true;
  neutral |= req.timeNeutral;
  deferrable &= req.dataSync && req.allowLazyEof;
  if (req.truncated) {
    ++truncates;
    truncateReq = &req;
    truncateHoldsToken = holdsToken;
  } else {
    hint = VersionedLength::mergeHint(hint, req.lengthHint);
  }
}

void BatchedOp::LengthEvidence::add(const CloseReq &req) {
  writeTimed |= req.mtime.has_value();
  if (!req.updateLength) return;
  update = true;
  neutral |= req.timeNeutral;
  deferrable = false;
  hint = VersionedLength::mergeHint(hint, req.lengthHint);
}

CoTryTask<BatchedOp::SyncResult> BatchedOp::syncAndClose(IReadWriteTransaction &txn, Inode &inode) {
  // A request holds the sole-writer credential if it echoes the current token and
  // the only write session belongs to its client. Every grant is fresh and any other
  // writable open revokes it, so that session is the one it was granted to; pruning
  // leaves the token but fails this check. Read before this batch removes sessions.
  // Only a truncate uses the credential for now, so only a truncate reads the sessions.
  const auto token = inode.isFile() ? inode.asFile().exclusiveWriteToken : std::nullopt;
  std::optional<FileSession> onlyWriter;
  if (token && config().otrunc_completion_hint() && std::any_of(syncs_.begin(), syncs_.end(), [&](auto &w) {
        return w.get().req.truncated && w.get().req.exclusiveWriteToken == token;
      })) {
    auto loaded = co_await FileSession::onlyWriter(txn, inode.id);
    CO_RETURN_ON_ERROR(loaded);
    onlyWriter = std::move(*loaded);
  }
  const auto holdsToken = [&](const SyncReq &req) {
    // The zero UUID is the caller's own, unverified claim to be the only writer. Only
    // a user who could open the file for writing can make it, as a credential's holder did.
    if (req.exclusiveWriteToken == Uuid::zero()) {
      return config().trust_zero_write_token() && !(inode.acl.iflags & FS_IMMUTABLE_FL) &&
             inode.acl.checkPermission(req.user, AccessType::WRITE).hasValue();
    }
    return onlyWriter && req.exclusiveWriteToken == token && req.client == onlyWriter->clientId;
  };

  // 1. Validate and merge. Non-optional times are applied here.
  SyncResult out;
  LengthEvidence ev;
  std::vector<FileSession> sessions;
  for (auto &waiter : syncs_) {
    if (waiter.get().replayed) continue;
    const auto &req = waiter.get().req;
    auto result = sync(inode, req);
    if (result.hasError()) {
      waiter.get().result = makeError(std::move(result.error()));
      continue;
    }
    out.dirty |= *result;
    ev.add(req, holdsToken(req));
  }
  for (auto &waiter : closes_) {
    if (waiter.get().replayed) continue;
    const auto &req = waiter.get().req;
    auto result = close(inode, req, out.sessionlessAtime);
    if (result.hasError()) {
      waiter.get().result = makeError(std::move(result.error()));
      continue;
    }
    out.dirty |= *result;
    ev.add(req);
    if (req.session) sessions.push_back(FileSession::create(inode.id, *req.session));
  }
  if (ev.update && !inode.isFile()) {
    XLOGF(DFATAL, "{} updateLength but not file, shouldn't happen", inode);
    co_return makeError(MetaCode::kFoundBug, "updateLength but not file");
  }

  // Publishing is valid with any number of writers, so a snapshot read suffices: a
  // racing open at worst sees its file published once more than necessary.
  bool lastWriterCloses = false;
  // A DataSync in this batch can activate lazy EOF before these sessions disappear.
  if (!sessions.empty() && (inode.hasLazyEof() || (ev.update && ev.deferrable))) {
    auto open = co_await FileSession::list(txn, inode.id, true /* snapshot */, sessions.size() + 1);
    CO_RETURN_ON_ERROR(open);
    lastWriterCloses = std::all_of(open->begin(), open->end(), [&](const FileSession &writer) {
      return std::any_of(sessions.begin(), sessions.end(), [&](const FileSession &closing) {
        return closing.sessionId == writer.sessionId;
      });
    });
  }

  // 2. Resolve the length.
  std::optional<LengthTarget> target;
  if (ev.update) {
    if (lastWriterCloses) ev.deferrable = false;
    auto resolved = co_await resolveLength(inode, ev);
    CO_RETURN_ON_ERROR(resolved);
    target = std::move(*resolved);
  } else if (lastWriterCloses && !closePublishFailed_) {
    // Every acknowledged EOF lies in the anchor's chunk, so its tail is the EOF. Leave
    // half of the operation's time for cleanup. RequestInfo does not interrupt an
    // in-flight storage RPC, so this is not a hard deadline for the transaction.
    const auto anchor = inode.asFile().getVersionedLength();
    if (!queriedLength_) {
      auto tail = co_await fileHelper().queryTailLength(flat::UserInfo(user_),
                                                        inode,
                                                        anchor.length,
                                                        config().operation_timeout() * 0.5);
      if (tail) {
        queriedLength_ = VersionedLength{tail->value_or(anchor.length), anchor.truncateVer};
      } else {
        XLOGF(WARN, "{} stays lazy after its last writer closed: {}", inode.id, tail.error());
        closePublishFailed_ = true;
      }
    }
    if (queriedLength_) {
      target = LengthTarget{*queriedLength_, false};
      // The DataSyncs that acknowledged this length carried its write times.
      ev.neutral = true;
    }
  }

  // 3. Remove closed sessions. Any session close revokes the credential; a delayed
  //    close of an older session may revoke a newer grant, which only costs queries.
  if (!sessions.empty()) {
    out.dirty |= std::exchange(inode.asFile().exclusiveWriteToken, std::nullopt).has_value();
    out.sessionRemoved = true;
  }
  for (auto &session : sessions) {
    CO_RETURN_ON_ERROR(co_await session.remove(txn));
  }

  // 4. Apply the target.
  if (target) {
    out.dirty |= applyLength(inode, *target, ev);
    out.ack = target->ack;
  }
  co_return out;
}

CoTryTask<BatchedOp::LengthTarget> BatchedOp::resolveLength(const Inode &inode, const LengthEvidence &ev) {
  const auto &file = inode.asFile();
  const auto current = file.getVersionedLength();

  if (ev.truncates) {
    // Ordinary write hints cannot prove the post-truncate length.
    bool probeTail = false;
    const auto proved = getTruncateHint(inode, ev, probeTail);
    auto length = probeTail ? co_await queryLength(inode, std::nullopt, true, proved->length)
                            : co_await queryLength(inode, proved, true, std::nullopt);
    CO_RETURN_ON_ERROR(length);
    co_return LengthTarget{*length, false};
  }

  const auto hinted = hintedLength(inode, ev.hint);
  // A lazy anchor may only be kept or set on the primary layout, and only with a usable
  // hint: without one the length has to be queried anyway. It needs no sole writer:
  // every hint is a lower bound of written data, whoever sends it.
  const bool deferrable = canDeferLength(inode, ev, hinted);

  if (!file.hasLazyEof()) {
    auto length = co_await queryLength(inode, hinted, false, std::nullopt);
    CO_RETURN_ON_ERROR(length);
    const bool activate = deferrable && length->truncateVer == current.truncateVer && length->length > current.length;
    co_return LengthTarget{*length, activate};
  }

  if (deferrable) co_return deferredTarget(inode, *hinted);
  // Any EOF acknowledged without a write lies in the anchor's chunk, and the
  // hinted length's chunk is at least as far. Its tail therefore covers all of them.
  auto length = co_await queryLength(inode, std::nullopt, false, hinted ? std::optional(hinted->length) : std::nullopt);
  CO_RETURN_ON_ERROR(length);
  co_return LengthTarget{*length, false};
}

bool BatchedOp::canDeferLength(const Inode &inode,
                               const LengthEvidence &ev,
                               const std::optional<VersionedLength> &hinted) const {
  const auto &file = inode.asFile();
  return ev.deferrable && hinted && config().lazy_eof() && !file.secondaryLayout &&
         file.secondaryLayoutStatus == SecondaryLayoutStatus::INVALID && file.layout.chunkSize.u64() != 0;
}

BatchedOp::LengthTarget BatchedOp::deferredTarget(const Inode &inode, const VersionedLength &hinted) const {
  // Lazy: the hinted length is only a lower bound, never the published EOF.
  const auto &file = inode.asFile();
  const auto current = file.getVersionedLength();
  const bool leftChunk = file.layout.tailChunk(hinted.length) > file.layout.tailChunk(current.length);
  return LengthTarget{leftChunk ? hinted : current, true, hinted};
}

bool BatchedOp::applyLength(Inode &inode, const LengthTarget &target, const LengthEvidence &ev) {
  auto &file = inode.asFile();
  const auto current = file.getVersionedLength();
  bool dirty = false;
  nextLength_ = target.length;

  if (target.length != current) {
    XLOGF_IF(FATAL,
             (target.length.truncateVer < current.truncateVer ||
              (target.length.truncateVer == current.truncateVer && target.length.length < current.length)),
             "file {}, newLength {} currLength {}",
             inode.id,
             target.length,
             current);
    // A client write time already accounts for this batch's data. Otherwise a
    // length/version change advances ctime with the meta clock; neutral growth
    // preserves mtime, since an explicit utimens may already cover those writes.
    // Unlike merged growth, a truncate is a known data event.
    if (!ev.writeTimed) {
      if (!ev.neutral || ev.truncates) {
        applyWriteTime(inode, now());
      } else {
        SetAttr::advanceAuto(inode.ctime, now());
      }
    }
    file.setVersionedLength(target.length);
    dirty = true;
  }
  if (target.lazy != file.hasLazyEof()) {
    if (target.lazy) {
      file.flags.set(File::Flags::kLazyEof);
    } else {
      file.flags.clear(File::Flags::kLazyEof);
    }
    dirty = true;
  }
  return dirty;
}

bool BatchedOp::applySyncTimes(Inode &inode, const SyncReq &req) {
  bool dirty = false;
  auto serverNow = UtcClock::now();
  dirty |= SetAttr::updateAtime(inode.atime,
                                req.atime ? std::optional(checkedClientTime(*req.atime,
                                                                            serverNow,
                                                                            config().client_time_max_ahead(),
                                                                            "sync_atime",
                                                                            config().time_granularity()))
                                          : std::nullopt);

  dirty |= applyWriteTime(inode,
                          req.mtime ? std::optional(checkedClientTime(*req.mtime,
                                                                      serverNow,
                                                                      config().client_time_max_ahead(),
                                                                      "sync_mtime",
                                                                      config().time_granularity()))
                                    : std::nullopt);

  return dirty;
}

Result<bool> BatchedOp::sync(Inode &inode, const SyncReq &req) {
  // check request
  RETURN_ON_ERROR(req.valid());
  RETURN_ON_ERROR(req.checkInodeFeatures(inode));
  if (req.inode != PathAt(inodeId_)) {
    XLOGF(DFATAL, "SyncReq {} shouldn't in batch of {}", req, inodeId_);
    return makeError(MetaCode::kFoundBug, "Invalid batchOp");
  }
  if ((req.updateLength || req.truncated || req.lengthHint) && !inode.isFile()) {
    return makeError(MetaCode::kNotFile, "update length but not file");
  }
  if ((req.atime || req.mtime) && !inode.isFile()) {
    // Directory and symlink times only come from meta and utimes.
    return makeError(MetaCode::kNotFile, "sync times but not file");
  }
  if (req.lengthHint && req.lengthHint->truncateVer > inode.asFile().truncateVer) {
    auto msg = fmt::format("inode {} hint truncateVer {} > current truncateVer {}",
                           inodeId_,
                           req.lengthHint->truncateVer,
                           inode.asFile().truncateVer);
    XLOG(DFATAL, msg);
    return makeError(MetaCode::kFoundBug, std::move(msg));
  }
  // A truncate is a data change. sync() authorizes nothing else, so only a caller allowed to write the file drops
  // the set-ID privileges.
  bool dirty = req.truncated && inode.acl.checkPermission(req.user, AccessType::WRITE).hasValue() &&
               SetAttr::killPrivileges(inode, req.user, now());
  // DataSync times are optional, see BatchedOp::run().
  if (!req.dataSync) dirty |= applySyncTimes(inode, req);
  return dirty;
}

Result<bool> BatchedOp::close(Inode &inode, const CloseReq &req, std::optional<UtcTime> &sessionlessAtime) {
  RETURN_ON_ERROR(req.valid());
  RETURN_ON_ERROR(req.checkInodeFeatures(inode));
  if (req.inode != PathAt(inodeId_)) {
    XLOGF(DFATAL, "CloseReq {} shouldn't batch of {}", req, inodeId_);
    return makeError(MetaCode::kFoundBug, "Invalid batchOp");
  }

  if ((req.session || req.sessionlessWrite || req.updateLength || req.atime || req.mtime) && !inode.isFile()) {
    return makeError(MetaCode::kNotFile);
  }

  bool dirty = false;
  auto serverNow = UtcClock::now();
  if (req.atime) {
    auto sample = checkedClientTime(*req.atime,
                                    serverNow,
                                    config().client_time_max_ahead(),
                                    "close_atime",
                                    config().time_granularity());
    if (req.sessionlessWrite) {
      if (!sessionlessAtime || sample > *sessionlessAtime) sessionlessAtime = sample;
    } else {
      dirty |= SetAttr::updateAtime(inode.atime, sample);
    }
  }

  dirty |= applyWriteTime(inode,
                          req.mtime ? std::optional(checkedClientTime(*req.mtime,
                                                                      serverNow,
                                                                      config().client_time_max_ahead(),
                                                                      "close_mtime",
                                                                      config().time_granularity()))
                                    : std::nullopt);
  return dirty;
}

std::optional<VersionedLength> BatchedOp::getTruncateHint(const Inode &inode,
                                                          const LengthEvidence &ev,
                                                          bool &probeTail) const {
  probeTail = false;
  const auto *request = ev.truncates == 1 ? ev.truncateReq : nullptr;
  if (config().ingore_length_hint() || !request || !request->truncateHint || !ev.hint) {
    return std::nullopt;
  }
  const auto &hint = *request->truncateHint;
  const auto current = inode.asFile().getVersionedLength();
  // A later completed truncate invalidates the storage result. Other writers
  // in this batch must be fully covered; otherwise query storage as before.
  if (hint.truncateVer != current.truncateVer || ev.hint->length > hint.length) {
    return std::nullopt;
  }
  // Always advance the version. Even a nondecreasing metadata update may have
  // removed unreported data beyond the target.
  const auto proved = VersionedLength{hint.length, current.truncateVer + 1};
  if (ev.truncateHoldsToken) {
    // No other writer opened since the grant, and the holder serializes its own
    // writes with the truncate; later ones are covered by the hint check above.
    return proved;
  }
  // A nondecreasing target cannot have removed published data.
  if (hint.length == 0 || hint.length < current.length) return std::nullopt;
  if (inode.hasLazyEof()) {
    // The published EOF is somewhere in the anchor's chunk. A target past that chunk
    // is nondecreasing. A target inside it may have cut an acknowledged write that
    // landed later, which can only show in that chunk's tail.
    const auto &layout = inode.asFile().layout;
    if (layout.chunkSize.u64() == 0) return std::nullopt;
    probeTail = layout.tailChunk(hint.length) == layout.tailChunk(current.length);
  }
  return proved;
}

std::optional<VersionedLength> BatchedOp::hintedLength(const Inode &inode, std::optional<VersionedLength> hint) const {
  if (!hint || config().ingore_length_hint()) return std::nullopt;
  const auto current = inode.asFile().getVersionedLength();
  if (current.truncateVer >= hint->truncateVer && current.length >= hint->length) {
    XLOGF(DBG, "don't need update {}, current {}, hint {}", inode.id, current, *hint);
    return current;
  }
  if (hint->truncateVer == current.truncateVer) {
    XLOGF(DBG, "update {} to hint {}, current {}", inode.id, *hint, current);
    return hint;
  }
  // An older-version write beyond the current length may have landed after the truncate.
  XLOGF_IF(DFATAL,
           hint->truncateVer > current.truncateVer,
           "file {}, hint {} > {}!!!",
           inode.id,
           hint->truncateVer,
           current.truncateVer);
  return std::nullopt;
}

CoTryTask<VersionedLength> BatchedOp::queryLength(const Inode &inode,
                                                  std::optional<VersionedLength> known,
                                                  bool truncate,
                                                  std::optional<uint64_t> probeAt) {
  XLOGF_IF(FATAL, !inode.isFile(), "not file");
  const auto current = inode.asFile().getVersionedLength();
  if (lengthUpdateVisible(inode)) {
    // The prior attempt's length update committed despite an uncertain reply.
    // Do not advance truncateVer again. This is not a cache of hint calculations.
    co_return *nextLength_;
  }
  if (queriedLength_) {
    // A storage observation has no dependency on what this attempt reads again,
    // such as the current set of write sessions behind a truncate proof.
    XLOGF(DBG, "inode {} reuse queried length {}", inode, *queriedLength_);
    co_return *queriedLength_;
  }
  if (known) {
    co_return *known;
  }

  if (probeAt) {
    // `probeAt` ends at written data or is a truncate target; the probe only adds what
    // was acknowledged above it without a metadata write. A tail no longer reaching it
    // was cut by a truncate Meta has not seen yet: as without lazy EOF, `probeAt`
    // stands until that truncate's own sync.
    auto tail = co_await fileHelper().queryTailLength(flat::UserInfo(user_), inode, *probeAt);
    CO_RETURN_ON_ERROR(tail);
    queriedLength_ = VersionedLength{tail->value_or(*probeAt), current.truncateVer + (truncate ? 1 : 0)};
    co_return *queriedLength_;
  }

  XLOGF(DBG,
        "need query length for {}, current {}, truncate {}, sync {}, close {}",
        inode.id,
        current,
        truncate,
        syncs_.size(),
        closes_.size());
  auto length = co_await fileHelper().queryLength(flat::UserInfo(user_), inode);
  CO_RETURN_ON_ERROR(length);
  XLOGF(DBG, "qeury length for {}, get {}", inode.id, *length);
  queriedLength_ = VersionedLength{*length, current.truncateVer + (truncate || *length < current.length ? 1 : 0)};
  co_return *queriedLength_;
}

CoTryTask<bool> BatchedOp::setAttr(IReadWriteTransaction &txn, Inode &inode) {
  auto dirty = false;
  auto oldAcl = inode.acl;
  for (auto &waiter : setattrs_) {
    if (waiter.get().result.has_value()) continue;
    const auto &req = waiter.get().req;
    if (req.path != PathAt(inodeId_)) {
      XLOGF(DFATAL, "SetAttrReq {} shouldn't in batch of {}", req, inodeId_);
      co_return makeError(MetaCode::kFoundBug, "Invalid batchOp");
    }
    auto result = SetAttr::check(inode, req, config(), gcManager().isProtectedDirectory(inode.id));
    if (result.hasError()) {
      waiter.get().result = makeError(result.error());
    } else {
      dirty |= SetAttr::apply(inode,
                              req,
                              config().time_granularity(),
                              config().dynamic_stripe_growth(),
                              config().client_time_max_ahead(),
                              config().userGroupsTrusted());
    }
  }

  if (inode.isDirectory() && inode.acl != oldAcl && inode.id != InodeId::root()) {
    XLOGF_IF(FATAL, !dirty, "acl changed but dirty not set");
    auto result = co_await inode.snapshotLoadDirEntry(txn);
    CO_RETURN_ON_ERROR(result);
    auto entry = DirEntry(*result);
    XLOGF_IF(DFATAL,
             (!inode.asDirectory().name.empty() && entry.name != inode.asDirectory().name),
             "{} != {}",
             entry.name,
             inode.asDirectory().name);
    if (inode.asDirectory().name.empty()) {
      inode.asDirectory().name = entry.name;
    }
    entry.dirAcl = inode.acl;
    CO_RETURN_ON_ERROR(co_await entry.addIntoReadConflict(txn));
    CO_RETURN_ON_ERROR(co_await entry.store(txn));
  }

  co_return dirty;
}

// Lives for one transaction attempt. Hard-link aliases share both the lock and
// the inode snapshot, including when the backend disables read-your-writes.
struct BatchedOp::CreateContext {
  struct InodeState {
    folly::coro::Mutex mutex;
    std::optional<Inode> inode;
  };

  InodeState &get(InodeId id) {
    auto states = inodes.lock();
    return states->try_emplace(id).first->second;
  }

  folly::Synchronized<std::map<InodeId, InodeState>, std::mutex> inodes;
  std::atomic<bool> failed{false};
};

CoTryTask<bool> BatchedOp::create(IReadWriteTransaction &txn, Inode &inode) {
  assert(!creates_.empty());
  inodeChanges_.lock()->clear();
  // Already known: the batch has read its inode. Without it nothing is labeled,
  // and without a read cache nothing is labeled either: skip the FDB call.
  createReadVersion_ = 0;
  if (meta_.readCache()) {
    auto readVersion = co_await txn.getReadVersion();
    if (readVersion && *readVersion > 0) createReadVersion_ = uint64_t(*readVersion);
  }
  for (auto &ref : creates_) {
    auto &waiter = ref.get();
    if (waiter.result.has_value()) continue;
    if (!inode.isDirectory()) {
      waiter.result = makeError(MetaCode::kNotDirectory);
    } else if (!inode.nlink) {
      waiter.result = makeError(MetaCode::kNotFound, fmt::format("Directory {} is removed", inodeId_));
    } else if (auto access = inode.acl.checkPermission(waiter.req.user, AccessType::EXEC); !access) {
      // This path bypasses PathResolveOp, including for opens of existing files.
      waiter.result = makeError(access.error());
    } else if (!waiter.req.session && waiter.req.flags.accessType() != AccessType::READ) {
      if (auto allowed = checkSessionlessWrite(config()); !allowed) waiter.result = makeError(allowed.error());
    }
  }

  // A new entry is a change of this directory; the caller stores it when this returns true.
  auto touch = [&](bool created) {
    return created && SetAttr::touchParent(inode, now(), config().dir_time_granularity());
  };
  if (creates_.size() == 1) {
    auto result = co_await create(txn, inode, nullptr, creates_.begin(), creates_.end());
    CO_RETURN_ON_ERROR(result);
    co_return touch(*result);
  }

  std::multimap<std::string, WaiterRef<CreateReq, CreateRsp>> map;
  for (auto &waiter : creates_) {
    if (waiter.get().result.has_value()) continue;
    const auto &name = waiter.get().req.path.path;
    if (UNLIKELY(!name || name->has_parent_path())) {
      auto msg = fmt::format("inode {}, create req {}", inodeId_, waiter.get().req);
      XLOG(DFATAL, msg);
      co_return makeError(MetaCode::kFoundBug, std::move(msg));
    }
    map.insert({name->string(), waiter});
  }

  CreateContext context;
  auto runGroup = [&](auto begin, auto end) -> CoTryTask<bool> {
    if (context.failed.load(std::memory_order_relaxed)) co_return false;
    auto result = co_await create(txn, inode, &context, begin, end);
    if (!result) context.failed.store(true, std::memory_order_relaxed);
    co_return result;
  };
  std::vector<CoTryTask<bool>> tasks;
  auto convert = [](auto &iter) { return iter.second; };
  for (auto begin = map.begin(); begin != map.end();) {
    auto end = map.upper_bound(begin->first);
    tasks.push_back(
        runGroup(boost::make_transform_iterator(begin, convert), boost::make_transform_iterator(end, convert)));
    begin = end;
  }
  if (tasks.size() == 1) {
    auto result = co_await std::move(tasks.front());
    CO_RETURN_ON_ERROR(result);
    co_return touch(*result);
  }

  // Refill a slot as soon as a name group finishes instead of waiting for a
  // whole wave. Always drain in-flight work before the transaction can retry.
  auto results = co_await folly::coro::collectAllWindowed(std::move(tasks), 8);
  bool created = false;
  for (auto &result : results) {
    CO_RETURN_ON_ERROR(result);
    created |= *result;
  }
  co_return touch(created);
}

CoTryTask<bool> BatchedOp::create(IReadWriteTransaction &txn,
                                  const Inode &parent,
                                  CreateContext *context,
                                  auto begin,
                                  auto end) {
  while (begin != end && begin->get().result.has_value()) ++begin;
  if (begin == end) {
    co_return false;
  }

  const auto &path = begin->get().req.path;
  XLOGF_IF(FATAL,
           (parent.id != inodeId_ || path.parent != inodeId_ || !path.path || path.path->has_parent_path()),
           "{}, {}, {}",
           parent.id,
           inodeId_,
           path);

  const auto &name = path.path->string();
  auto entry = co_await DirEntry::snapshotLoad(txn, inodeId_, name);
  CO_RETURN_ON_ERROR(entry);
  XLOGF(DBG, "entry {}/{} -> {}", inodeId_, name, OptionalFmt(*entry));

  if (entry->has_value()) {
    if (!context) {
      auto inode = co_await entry->value().snapshotLoadInode(txn);
      CO_RETURN_ON_ERROR(inode);
      CO_RETURN_ON_ERROR(co_await openExists(txn, *inode, **entry, begin, end));
      co_return false;
    }
    auto &state = context->get(entry->value().id);
    auto guard = co_await state.mutex.co_scoped_lock();
    if (context->failed.load(std::memory_order_relaxed)) co_return false;
    if (!state.inode) {
      auto inode = co_await entry->value().snapshotLoadInode(txn);
      CO_RETURN_ON_ERROR(inode);
      state.inode = std::move(*inode);
    }
    if (UNLIKELY(state.inode->getType() != entry->value().type)) {
      auto msg = fmt::format("DirEntry {} refers to incompatible cached inode {}", **entry, *state.inode);
      XLOGF(CRITICAL, "Metadata inconsistent: {}", msg);
      co_return makeError(MetaCode::kInconsistent, std::move(msg));
    }
    CO_RETURN_ON_ERROR(co_await openExists(txn, *state.inode, **entry, begin, end));
    co_return false;
  }

  for (auto iter = begin; iter != end; iter++) {
    auto &waiter = iter->get();
    if (waiter.result.has_value()) continue;
    auto result = co_await create(txn, parent, waiter.req);
    CO_RETURN_ON_TXN_ERROR(result);
    if (result.hasError()) {
      waiter.result = makeError(std::move(result.error()));
    } else {
      auto &[inode, entry] = *result;
      waiter.result = CreateRsp(inode, false /* needTrunc */);
      waiter.copyChanges = changeInode(inode.id, false);
      waiter.attemptedCreation = true;
      waiter.createdFile = true;
      CO_RETURN_ON_ERROR(co_await openExists(txn, inode, entry, std::next(iter), end));
      co_return true;
    }
  }

  co_return false;
}

CoTryTask<std::pair<Inode, DirEntry>> BatchedOp::create(IReadWriteTransaction &txn,
                                                        const Inode &parent,
                                                        const CreateReq &req) {
  CO_RETURN_ON_ERROR(req.valid());
  auto parentId = inodeId_;
  auto parentAcl = parent.acl;
  const auto &name = req.path.path->string();

  if (!parent.nlink) {
    co_return makeError(MetaCode::kNotFound, fmt::format("{}, Directory {} is removed", req.path, parentId));
  }
  if (parent.asDirectory().isBlobDir()) {
    // blobs are created directly on storage by the fuse client, never through meta
    co_return makeError(StatusCode::kNotSupported, "can't create file in blob dir");
  }

  CO_RETURN_ON_ERROR(req.path.validForCreate());
  CO_RETURN_ON_ERROR(parentAcl.checkPermission(req.user, AccessType::WRITE));
  CO_RETURN_ON_ERROR(parent.asDirectory().checkLock(req.client));

  auto layout = req.layout;
  if (!layout.has_value()) {
    // user doesn't specific layout, inherit parent directory's layout.
    layout = parent.asDirectory().layout;
  }

  config().resolveProgressiveStripe(*layout);
  CO_RETURN_ON_ERROR(req.checkLayoutFeatures(*layout));
  if (!layout->empty()) {
    CO_RETURN_ON_ERROR(co_await chainAlloc().checkLayoutValid(*layout));
  } else {
    CO_RETURN_ON_ERROR(co_await chainAlloc().allocateChainsForLayout(*layout));
  }

  auto inodeId = co_await allocateInodeId(txn);
  CO_RETURN_ON_ERROR(inodeId);

  auto entry = DirEntry::newFile(parentId, name, *inodeId);
  entry.uuid = req.uuid;
  // The creating client's clock keeps a new file ordered with that client's writes.
  auto inode = Inode::newFile(*inodeId,
                              Acl(req.user.uid, req.user.gid, meta::Permission(req.perm & ALLPERMS)),
                              std::move(*layout),
                              req.clientTime ? checkedClientTime(*req.clientTime,
                                                                 UtcClock::now(),
                                                                 config().client_time_max_ahead(),
                                                                 "create",
                                                                 config().time_granularity())
                                             : now());
#ifndef NDEBUG
  if (config().test_random_layout_version()) {
    inode.asFile().layout.version = LayoutVersion(folly::Random::rand32());
  }
#endif
  if (config().dynamic_stripe() && req.dynStripe) {
    inode.asFile().dynStripe = config().dynamicStripeInitial(inode.asFile().layout, name);
  }

  if (parentAcl.perm & S_ISGID) {
    // The set-group-ID bit (S_ISGID) has several special uses.
    // For a directory, it indicates that BSD semantics are to be used for that directory:
    // files created there inherit their group ID from the directory, not from the effective group ID of the creating
    // process, and directories created there will also get the S_ISGID bit set
    inode.acl.gid = parentAcl.gid;
    inode.acl.perm = SetAttr::inheritedGroupPerm(inode.acl.perm, parentAcl.gid, req.user, config().userGroupsTrusted());
  }

  // NOTE: add parent inode and dirEntry into read conflict set.
  // add parent inode into read conflict set to prevent parent is removed concurrently
  CO_RETURN_ON_ERROR(co_await Inode(parentId).addIntoReadConflict(txn));
  // add directory entry into read conflict set to prevent concurrent create
  CO_RETURN_ON_ERROR(co_await entry.addIntoReadConflict(txn));

  // create inode and dirEntry
  CO_RETURN_ON_ERROR(co_await entry.store(txn));
  CO_RETURN_ON_ERROR(co_await inode.store(txn));

  // A new file has nothing to truncate, so its writer is not granted the credential
  // and no session is looked up.
  if (req.flags.accessType() != AccessType::READ) {
    if (req.session) {
      CO_RETURN_ON_ERROR(co_await FileSession::create(inode.id, req.session.value()).storeForOpen(txn, inode));
    }
    // A fresh inode has no credential yet, and no other transaction can name it.
    openWrite.addSample(1);
  }

  co_return std::make_pair(inode, entry);
}

CoTryTask<void> BatchedOp::openExists(IReadWriteTransaction &txn,
                                      Inode &inode,
                                      const DirEntry &entry,
                                      auto begin,
                                      auto end) {
  bool dirty = false;
  for (auto iter = begin; iter != end; iter++) {
    auto &waiter = iter->get();
    if (waiter.result.has_value()) {
      continue;  // already rejected in create()
    }
    auto &req = waiter.req;
    const auto replay = isCreateReplay(entry, req);
    // Trusted clients reuse a UUID only for retries of the same creation.
    // The local attempt flag determines audit ownership, not replay permission.
    waiter.createdFile = replay && waiter.attemptedCreation;
    auto result = co_await openExists(txn, inode, req, replay);
    CO_RETURN_ON_TXN_ERROR(result);
    if (result.hasError()) {
      waiter.result = makeError(std::move(result.error()));
    } else {
      waiter.replayed = replay;
      auto truncated = !replay && req.flags.contains(O_TRUNC);
      auto token = truncated ? inode.asFile().exclusiveWriteToken : std::nullopt;
      waiter.copyChanges = changeInode(inode.id, *result);
      waiter.result = CreateRsp(inode, truncated, token);
      dirty |= *result;
    }
  }

  if (dirty) {
    CO_RETURN_ON_ERROR(co_await inode.addIntoReadConflict(txn));
    CO_RETURN_ON_ERROR(co_await inode.store(txn));
  }

  co_return Void{};
}

CoTryTask<bool> BatchedOp::openExists(IReadWriteTransaction &txn, Inode &inode, const CreateReq &req, bool replay) {
  CO_RETURN_ON_ERROR(req.valid());
  CO_RETURN_ON_ERROR(req.checkInodeFeatures(inode));
  if (inode.isSymlink()) {
    // todo: rarely happens, how to handle this gracefully?
    auto msg = fmt::format("req {}, found symlink {}", req, inode);
    XLOG(WARN, msg);
    co_return makeError(MetaCode::kBusy, std::move(msg));
  }
  if (inode.isSpecial()) {
    co_return makeError(MetaCode::kNotFile, fmt::format("inode {} is a special file", inode.id));
  }
  if (!inode.isFile()) {
    assert(inode.isDirectory());
    co_return makeError(MetaCode::kIsDirectory);
  }
  if (req.flags.contains(O_EXCL) && !replay) {
    co_return makeError(MetaCode::kExists);
  }

  // check permission
  if (req.flags.accessType() != AccessType::READ && (inode.acl.iflags & FS_IMMUTABLE_FL)) {
    co_return makeError(MetaCode::kNoPermission, fmt::format("FS_IMMUTABLE_FL set on inode {}", inode.id));
  }
  if (req.flags.accessType() != AccessType::READ &&
      inode.asFile().secondaryLayoutStatus == SecondaryLayoutStatus::MIGRATING) {
    co_return makeError(MetaCode::kNoPermission, fmt::format("{} is migrating", inode.id));
  }
  // Recover the original create, including modes such as 0444 or 0000.
  // A different UUID is a normal open and must obey the target ACL.
  if (!replay) {
    CO_RETURN_ON_ERROR(inode.acl.checkPermission(req.user, req.flags.accessType()));
  }
  // check hole
  auto rdonly = req.flags.accessType() == AccessType::READ;
  if (rdonly && inode.asFile().hasHole() && config().check_file_hole()) {
    XLOGF(WARN, "Inode {} contains hole, don't allow O_RDONLY", inode.id);
    co_return makeError(MetaCode::kFileHasHole);
  }

  if (replay) {
    co_return co_await prepareCreateReplay(txn, inode, req);
  }

  auto dirty = !rdonly && SetAttr::killPrivileges(inode, req.user, now());
  if (!rdonly) {
    if (!req.dynStripe && inode.asFile().dynStripe && inode.asFile().dynStripe < inode.asFile().layout.stripeSize) {
      dirty |= SetAttr::update(inode.asFile().dynStripe, 0u);
    }
  }
  if (!req.session && !rdonly) {
    // Revoke the credential visible in this snapshot. The read conflict protects transactions
    // that write. An otherwise read-only open can be ordered before a concurrent grant.
    CO_RETURN_ON_ERROR(co_await inode.addIntoReadConflict(txn));
    dirty |= std::exchange(inode.asFile().exclusiveWriteToken, std::nullopt).has_value();
    openWrite.addSample(1);
  }
  if (req.session && !rdonly) {
    // Only an O_TRUNC open is granted the writer credential for now. Multi-request
    // create batches never grant: a later writable open can revoke a token already
    // copied into an earlier response, and with RYW disabled may not even observe
    // the earlier session.
    const bool grant = creates_.size() == 1 && req.flags.contains(O_TRUNC) && config().otrunc_completion_hint();
    auto session = FileSession::create(inode.id, req.session.value());
    auto updated = co_await session.storeForOpen(txn, inode, grant);
    CO_RETURN_ON_ERROR(updated);
    dirty |= *updated;
    openWrite.addSample(1);
  }
  co_return dirty;
}

uint32_t BatchedOp::changeInode(InodeId id, bool changed) {
  auto changes = inodeChanges_.lock();
  auto &count = (*changes)[id];
  if (changed) ++count;
  return count;
}

void BatchedOp::labelCreate(const CreateReq &req, CreateRsp &rsp, uint32_t copyChanges) {
  if (!txn_) return;
  auto label = [&](std::string_view key, bool final) -> uint64_t {
    auto written = txn_->committedLabel(key);
    if (!written) return meta_.labelOf(rsp.stat, createReadVersion_);
    return final ? meta_.labelOf(rsp.stat, *written) : 0;
  };
  rsp.version = label(Inode::packKey(rsp.stat.id), copyChanges == changeInode(rsp.stat.id, false));
  // A batched request names one entry of this directory, which names the inode
  // directly; the batch never changes an entry it did not write.
  rsp.entryVersion = label(DirEntry::packKey(req.path.parent, req.path.path->string()), true);
}

uint64_t BatchedOp::labelReturned(const Inode &inode) {
  if (!txn_ || !storedReturned_) return 0;
  auto written = txn_->committedLabel(Inode::packKey(inode.id));
  return written ? meta_.labelOf(inode, *written) : 0;
}

void BatchedOp::retry(const Status &error) {
  Operation<Inode>::retry(error);
  for (auto &waiter : syncs_) {
    if (!waiter.get().replayed) waiter.get().result = std::nullopt;
  }
  for (auto &waiter : closes_) {
    if (!waiter.get().replayed) waiter.get().result = std::nullopt;
  }
  for (auto &waiter : setattrs_) {
    waiter.get().result = std::nullopt;
  }
  for (auto &waiter : creates_) {
    waiter.get().result = std::nullopt;
    waiter.get().replayed = false;
    waiter.get().createdFile = false;
  }
}

/** BatchedOp::Waiter */
template <>
void BatchedOp::Waiter<CreateReq, CreateRsp>::finish(BatchedOp &op, const Result<Inode> &r) {
  SCOPE_EXIT { baton.post(); };
  if (r.hasError() && (!result.has_value() || result->hasValue())) {
    // A candidate response is not successful until the whole batch commits.
    result = makeError(r.error());
    return;
  }
  XLOGF_IF(FATAL, !result.has_value(), "req {}, no result", req);
  if (result->hasError()) {
    return;
  }

  op.labelCreate(req, result->value(), copyChanges);
  auto inode = result->value().stat;
  if (createdFile) {
    op.addEvent(Event::Type::Create)
        .addField("parent", req.path.parent)
        .addField("name", req.path.path->string())
        .addField("inode", inode.id)
        .addField("user", req.user.uid)
        .addField("host", req.client.hostname)
        .addRequestIps(req)
        .addField("chain_table", inode.asFile().layout.tableId);
    op.addTrace(
        MetaEventTrace{
            .eventType = Event::Type::Create,
            .inodeId = inode.id,
            .parentId = req.path.parent,
            .entryName = req.path.path->string(),
            .userId = req.user.uid,
            .client = req.client,
            .tableId = inode.asFile().layout.tableId,
        },
        req);
  }
  if (req.flags.accessType() != AccessType::READ && (!replayed || createdFile)) {
    op.addEvent(Event::Type::OpenWrite)
        .addField("inode", inode.id)
        .addField("owner", inode.acl.uid)
        .addField("user", req.user.uid)
        .addField("host", req.client.hostname)
        .addRequestIps(req)
        .addField("length", inode.asFile().length)
        .addField("truncateVer", inode.asFile().truncateVer)
        .addField("dynStripe", inode.asFile().dynStripe)
        .addField("otrunc", req.flags.contains(O_TRUNC));
    op.addTrace(
        MetaEventTrace{
            .eventType = Event::Type::OpenWrite,
            .inodeId = inode.id,
            .ownerId = inode.acl.uid,
            .userId = req.user.uid,
            .client = req.client,
            .length = inode.asFile().length,
            .truncateVer = inode.asFile().truncateVer,
            .dynStripe = inode.asFile().dynStripe,
            .oflags = req.flags,
        },
        req);
  }
}

template <>
void BatchedOp::Waiter<SyncReq, SyncRsp>::finish(BatchedOp &op, const Result<Inode> &r) {
  if (replayed) {
    // This response was committed by an earlier batch, even if other requests in this batch failed.
    baton.post();
    return;
  }
  if (!result.has_value()) {
    // A request with no time event has nothing left to publish. timeNeutral is
    // still an event: its caller must preserve that intent until length publication.
    const bool noTimeEvents = !req.atime && !req.mtime && !req.timeNeutral;
    result = r.then([&](auto &inode) {
      SyncRsp rsp(inode, !req.dataSync || noTimeEvents || op.dataSyncTimesCommitted_);
      rsp.version = op.labelReturned(inode);
      return rsp;
    });
  }
  if (r.hasValue() && !hasError() &&
      ((req.updateLength && op.queriedLength_.has_value()) || req.timeNeutral || req.mtime || req.dataSync)) {
    // OperationDriver calls finish only after commit. Time events also need deduplication when
    // length came from a hint (or was not requested). Publish before waking the next batch.
    op.meta_.getResultCache().put(resultCacheKey(req),
                                  result.value()->stat,
                                  std::nullopt,
                                  result.value()->timesCommitted);
  }
  if (!hasError()) {
    auto &inode = result.value()->stat;
    XLOGF_IF(DFATAL, req.truncated && !inode.isFile(), "req {} success, but inode {} is not file", req, inode);
    if (inode.isFile()) {
      if (req.truncated) {
        op.addEvent(Event::Type::Truncate)
            .addField("inode", inode.id)
            .addField("length", inode.asFile().length)
            .addField("truncateVer", inode.asFile().truncateVer)
            .addField("dynStripe", inode.asFile().dynStripe)
            .addField("user", req.user.uid)
            .addField("host", req.client.hostname)
            .addRequestIps(req);
        op.addTrace(
            MetaEventTrace{
                .eventType = Event::Type::Truncate,
                .inodeId = inode.id,
                .userId = req.user.uid,
                .client = req.client,
                .length = inode.asFile().length,
                .truncateVer = inode.asFile().truncateVer,
                .dynStripe = inode.asFile().dynStripe,
            },
            req);
      } else {
        op.addTrace(
            MetaEventTrace{
                .eventType = Event::Type::Sync,
                .inodeId = inode.id,
                .ownerId = inode.acl.uid,
                .userId = req.user.uid,
                .client = req.client,
                .length = inode.asFile().length,
                .dynStripe = inode.asFile().dynStripe,
            },
            req);
      }
    }
  }
  baton.post();
}

template <>
void BatchedOp::Waiter<CloseReq, CloseRsp>::finish(BatchedOp &op, const Result<Inode> &r) {
  if (replayed) {
    // This response was committed by an earlier batch, even if other requests in this batch failed.
    baton.post();
    return;
  }
  if (!result.has_value()) {
    result = r.then([&](auto &inode) {
      CloseRsp rsp(inode);
      rsp.version = op.labelReturned(inode);
      return rsp;
    });
  }
  if (r.hasValue() && !hasError() &&
      ((req.updateLength && op.queriedLength_.has_value()) || req.timeNeutral || req.mtime || req.sessionlessWrite)) {
    // OperationDriver calls finish only after commit. Time events also need deduplication when
    // length came from a hint (or was not requested). Publish before waking the next batch.
    op.meta_.getResultCache().put(resultCacheKey(req), result.value()->stat);
  }
  if ((req.session || req.sessionlessWrite) && !hasError()) {
    auto &inode = result.value()->stat;
    XLOGF_IF(DFATAL, !inode.isFile(), "req {} success, but inode {} is not file", req, inode);
    if (inode.isFile()) {
      op.addEvent(Event::Type::CloseWrite)
          .addField("inode", inode.id.toHexString())
          .addField("owner", inode.acl.uid)
          .addField("user", req.user.uid)
          .addField("host", req.client.hostname)
          .addRequestIps(req)
          .addField("length", inode.asFile().length)
          .addField("truncateVer", inode.asFile().truncateVer)
          .addField("dynStripe", inode.asFile().dynStripe)
          .addField("prune", req.pruneSession);
      op.addTrace(
          MetaEventTrace{
              .eventType = Event::Type::CloseWrite,
              .inodeId = inode.id,
              .ownerId = inode.acl.uid,
              .userId = req.user.uid,
              .client = req.client,
              .length = inode.asFile().length,
              .truncateVer = inode.asFile().truncateVer,
              .dynStripe = inode.asFile().dynStripe,
              .pruneSession = req.pruneSession,
          },
          req);
    }
  }
  baton.post();
}

template <>
void BatchedOp::Waiter<SetAttrReq, SetAttrRsp>::finish(BatchedOp &op, const Result<Inode> &r) {
  if (!result.has_value()) {
    result = r.then([&](auto &inode) {
      SetAttrRsp rsp(inode);
      rsp.version = op.labelReturned(inode);
      return rsp;
    });
  }
  if (!hasError()) {
    if (req.uid || req.gid || req.perm || req.iflags) op.aclCache().invalid(result.value()->stat.id);
    SetAttr::addEvent(op, req, result.value()->stat);
  }
  baton.post();
}

void BatchedOp::finish(const Result<Inode> &result) {
  batchCnt.addSample(numReqs_);
  for (auto &waiter : syncs_) {
    waiter.get().finish(*this, result);
  }
  for (auto &waiter : closes_) {
    waiter.get().finish(*this, result);
  }
  for (auto &waiter : setattrs_) {
    waiter.get().finish(*this, result);
  }
  for (auto &waiter : creates_) {
    waiter.get().finish(*this, result);
  }
  Operation<Inode>::finish(result);
}

}  // namespace hf3fs::meta::server
