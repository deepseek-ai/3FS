#pragma once

#include <atomic>
#include <cassert>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/Utility.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Shards.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
namespace hf3fs::meta::server {

class MetaOperator;

class BatchedOp : public Operation<Inode> {
 public:
  static bool mayHaveCachedResult(const SyncReq &req) { return req.updateLength || req.mtime; }
  static bool mayHaveCachedResult(const CloseReq &req) { return req.updateLength || req.mtime || req.sessionlessWrite; }

  template <typename Req, typename Rsp>
  struct Waiter : folly::NonCopyableNonMovable {
    Req req;
    std::optional<Result<Rsp>> result;
    folly::coro::Baton baton;
    bool attemptedCreation = false;  // Retained across retries, for creation audit only.
    bool createdFile = false;        // This attempt created or recovered that creation.
    bool replayed = false;           // Result recovered from an earlier execution.
    // Creates and opens: how many times this attempt had changed the returned
    // inode in memory when its copy was taken, see labelCreate().
    uint32_t copyChanges = 0;

    Waiter(Req req)
        : req(std::move(req)) {}

    Result<Rsp> getResult() {
      XLOGF_IF(FATAL, !result.has_value(), "result not set");
      return *result;
    }

    bool hasError() const { return result.has_value() && result->hasError(); }

    void finish(BatchedOp &op, const Result<Inode> &r);
  };

  BatchedOp(MetaStore &meta, InodeId inodeId)
      : Operation(meta),
        inodeId_(inodeId) {}

  std::string_view name() const override { return "batchedOp"; }

  flat::Uid user() const override { return user_; }

  template <typename Req, typename Rsp>
  void add(Waiter<Req, Rsp> &waiter);

  template <>
  void add(Waiter<SyncReq, SyncRsp> &waiter) {
    XLOGF_IF(FATAL, waiter.req.inode != inodeId_, "{} != {}", waiter.req.inode, inodeId_);
    addReq(syncs_, waiter);
  }

  template <>
  void add(Waiter<CloseReq, CloseRsp> &waiter) {
    XLOGF_IF(FATAL, waiter.req.inode != inodeId_, "{} != {}", waiter.req.inode, inodeId_);
    addReq(closes_, waiter);
  }

  template <>
  void add(Waiter<SetAttrReq, SetAttrRsp> &waiter) {
    XLOGF_IF(FATAL, waiter.req.path != PathAt(inodeId_), "{} != {}", waiter.req.path, PathAt(inodeId_));
    addReq(setattrs_, waiter);
  }

  template <>
  void add(Waiter<CreateReq, CreateRsp> &waiter) {
    XLOGF_IF(FATAL,
             (waiter.req.path.parent != inodeId_ || !waiter.req.path.path || waiter.req.path.path->has_parent_path()),
             "path {}, inodeId {}",
             waiter.req.path,
             inodeId_);
    addReq(creates_, waiter);
  }

  CoTryTask<Inode> run(IReadWriteTransaction &txn) override;

  // Called after acquiring the inode's batch slot, so queued retries see the previous batch's results.
  // Returns an inode only when every request was replayed and no transaction is needed.
  std::optional<Inode> replayCachedResults();

  // A pure DataSync batch can finish without the business transaction when a
  // validated local inode proves that its persisted fields would stay unchanged.
  // A lazy acknowledgement additionally confirms on a transaction from `engine`
  // that this server still owns the inode. A miss leaves length/replay state
  // untouched; failed validation may stop the fallback from refilling the cache.
  CoTask<std::optional<Inode>> tryCachedDataSync(MetaCache &cache, kv::IKVEngine &engine);

  void retry(const Status &error) override;

  void finish(const Result<Inode> &result) override;

  size_t numReqs() const { return numReqs_; }

  // for test
  static CoTryTask<CreateRsp> create(MetaStore &store, IReadWriteTransaction &txn, CreateReq req) {
    Waiter<CreateReq, CreateRsp> waiter(req);
    BatchedOp op(store, req.path.parent);
    op.add(waiter);
    op.finish(co_await op.run(txn));
    co_return waiter.getResult();
  }

 private:
  friend class MetaOperator;

  template <typename Req, typename Rsp>
  using WaiterRef = std::reference_wrapper<Waiter<Req, Rsp>>;

  void addReq(auto &reqs, auto &waiter) {
    if (numReqs_ == 0) {
      user_ = waiter.req.user.uid;
    }
    reqs.emplace_back(waiter);
    numReqs_++;
  }

  CoTryTask<bool> setAttr(IReadWriteTransaction &txn, Inode &inode);

  // Outcome of one attempt's sync/close requests.
  struct SyncResult {
    bool dirty = false;           // the inode changed
    bool sessionRemoved = false;  // session keys are cleared even if the inode is unchanged
    std::optional<UtcTime> sessionlessAtime;
    // A deferred DataSync acknowledges a length without changing the durable anchor.
    // It belongs in the response snapshot only, never in FDB.
    std::optional<VersionedLength> ack;
  };

  CoTryTask<SyncResult> syncAndClose(IReadWriteTransaction &txn, Inode &inode);

  // Whether a sync/close commit must land before the next Distributor membership change, given
  // the inode as it will be stored and what this attempt read: its lazy EOF flag and truncateVer.
  bool mustPrecedeMembershipChange(const Inode &inode, bool wasLazy, uint64_t truncateVer, bool sessionRemoved) const;

  // What one batch's sync/close requests say about the file length. Only requests
  // with updateLength take part; pure session cleanup and time-only events do not.
  struct LengthEvidence {
    bool update = false;
    size_t truncates = 0;
    const SyncReq *truncateReq = nullptr;
    // The truncate request echoes a valid credential, held since before its chunk removal.
    bool truncateHoldsToken = false;
    // Merged growth hint of the non-truncate length requests, nullopt if any lacks one.
    std::optional<VersionedLength> hint = VersionedLength{0, 0};
    // Every length request is a DataSync that allows lazy EOF.
    bool deferrable = true;
    // Timestamps of a length change, see applyLength().
    bool writeTimed = false;
    bool neutral = false;

    void add(const SyncReq &req, bool holdsToken);
    void add(const CloseReq &req);
  };

  // Target of the length rules: the persisted length and representation, plus an
  // optional acknowledgement that is returned to the caller but not persisted.
  struct LengthTarget {
    VersionedLength length;
    bool lazy = false;
    std::optional<VersionedLength> ack = std::nullopt;
  };

  // Picks the target by the sync length rules (see the .cc). It only decides;
  // transaction-retry state is confined to queryLength().
  CoTryTask<LengthTarget> resolveLength(const Inode &inode, const LengthEvidence &ev);

  // tryCachedDataSync() for a batch known to hold nothing but DataSyncs.
  CoTask<std::optional<Inode>> cachedDataSync(MetaCache &cache, kv::IKVEngine &engine);

  bool canDeferLength(const Inode &inode, const LengthEvidence &ev, const std::optional<VersionedLength> &hinted) const;
  // What a deferrable batch does to a lazy anchor, without asking storage: the
  // anchor only moves when the hint leaves its chunk.
  LengthTarget deferredTarget(const Inode &inode, const VersionedLength &hinted) const;

  bool applyLength(Inode &inode, const LengthTarget &target, const LengthEvidence &ev);

  bool applySyncTimes(Inode &inode, const SyncReq &req);

  // Validate a request and apply its non-optional timestamps.
  Result<bool> sync(Inode &inode, const SyncReq &req);
  Result<bool> close(Inode &inode, const CloseReq &req, std::optional<UtcTime> &sessionlessAtime);

  struct CreateContext;

  CoTryTask<bool> create(IReadWriteTransaction &txn, Inode &inode);

  CoTryTask<bool> create(IReadWriteTransaction &txn, const Inode &parent, CreateContext *context, auto begin, auto end);

  CoTryTask<std::pair<Inode, DirEntry>> create(IReadWriteTransaction &txn, const Inode &parent, const CreateReq &req);

  CoTryTask<void> openExists(IReadWriteTransaction &txn, Inode &inode, const DirEntry &entry, auto begin, auto end);

  CoTryTask<bool> openExists(IReadWriteTransaction &txn, Inode &inode, const CreateReq &req, bool replay);

  // Conditional-stat labels of a committed create/open reply. A copy equals the
  // committed inode when no change followed it in this attempt: one store
  // writes the last in-memory state. An inode the attempt did not write is the
  // value read at the attempt's read version.
  uint32_t changeInode(InodeId id, bool changed);
  void labelCreate(const CreateReq &req, CreateRsp &rsp, uint32_t copyChanges);
  // Label of the batch inode a committed sync/close/setattr reply carries: the
  // commit version when the attempt stored exactly that inode, else 0. An
  // unwritten inode is not labeled: whether its in-memory copy still equals the
  // value read is not tracked.
  uint64_t labelReturned(const Inode &inode);
  // The lengths a batch establishes without a full query, nullopt if it cannot: the
  // target of a verified truncate, and the ordinary hint rule max(length, hint). With
  // `probeTail` the truncate target additionally needs the tail of its own chunk.
  std::optional<VersionedLength> getTruncateHint(const Inode &inode, const LengthEvidence &ev, bool &probeTail) const;
  std::optional<VersionedLength> hintedLength(const Inode &inode, std::optional<VersionedLength> hint) const;

  // The length to store, by decreasing preference: the update a previous attempt
  // already committed, this batch's earlier storage observation, `known`, then
  // one storage query: the tail chunk of `probeAt` if given, else the full length.
  CoTryTask<VersionedLength> queryLength(const Inode &inode,
                                         std::optional<VersionedLength> known,
                                         bool truncate,
                                         std::optional<uint64_t> probeAt);

  bool lengthUpdateVisible(const Inode &inode) const {
    return nextLength_ && nextLength_ != currLength_ && *nextLength_ == inode.asFile().getVersionedLength();
  }

  // requests
  InodeId inodeId_;
  flat::Uid user_;  // use first uid
  std::vector<WaiterRef<SetAttrReq, SetAttrRsp>> setattrs_;
  std::vector<WaiterRef<SyncReq, SyncRsp>> syncs_;
  std::vector<WaiterRef<CloseReq, CloseRsp>> closes_;
  std::vector<WaiterRef<CreateReq, CreateRsp>> creates_;
  size_t numReqs_ = 0;

  // Whether the last attempt wrote, so that optional DataSync times went with it.
  // Assigned by every successful run()/tryCachedDataSync(), read by finish().
  bool dataSyncTimesCommitted_ = false;
  // After a locked/unavailable cache lookup the fallback does not refill the
  // cache: a value read under a write in flight is about to be invalidated.
  bool admitCacheFill_ = true;

  // Labels for replies: the last attempt's transaction, alive until finish();
  // whether it stored the batch inode exactly as returned; for create/open, its
  // read version and the in-memory changes per inode.
  IReadWriteTransaction *txn_ = nullptr;
  bool storedReturned_ = false;
  uint64_t createReadVersion_ = 0;
  folly::Synchronized<std::map<InodeId, uint32_t>, std::mutex> inodeChanges_;

  // state
  std::optional<kv::Versionstamp> versionstamp_;
  std::optional<VersionedLength> currLength_;
  // Last attempted update, used for consistency checks and MaybeCommitted.
  std::optional<VersionedLength> nextLength_;
  // Only storage-query results (full or tail point query) are reused across
  // uncommitted transaction retries.
  std::optional<VersionedLength> queriedLength_;
  // The optional tail read of a last-writer session cleanup failed; retries skip it.
  bool closePublishFailed_ = false;
};

}  // namespace hf3fs::meta::server
