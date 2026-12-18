#include "MgmtdTargetInfoPersister.h"

#include <map>

#include "common/utils/OptionalUtils.h"
#include "core/utils/ServiceOperation.h"
#include "core/utils/runOp.h"
#include "mgmtd/service/MgmtdState.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {

#define OP_NAME "PersistTargetInfo"

struct Op : core::ServiceOperationWithMetric<"MgmtdService", OP_NAME, "bg"> {
  String toStringImpl() const final { return OP_NAME; }

  auto handle(MgmtdState &state) -> CoTryTask<void> {
    struct Candidate {
      flat::TargetInfo info;
      flat::ChainVersion chainVersion;
    };

    std::vector<Candidate> candidates;
    SteadyTime leaseStartTs;
    UtcTime expectedLeaseStart;
    {
      // The lease slot and MgmtdData are not one atomic snapshot. Read the lease first:
      // bootstrap publishes the data before clearing the bootstrapping flag, so a trusted
      // lease is never paired with stale pre-bootstrap data.
      auto leasePtr = state.loadLease();
      if (leasePtr->bootstrapping || !leasePtr->lease) {
        co_return Void{};
      }
      expectedLeaseStart = leasePtr->lease->leaseStart;
      auto dataPtr = state.loadData();
      leaseStartTs = dataPtr->leaseStartTs;
      const auto &ri = dataPtr->routingInfo;
      for (const auto &[tid, ti] : ri.getTargets()) {
        // Do not persist anything before the initial load applied the persisted info to this
        // target: storeTargetInfo stores the whole record, persisting too early would overwrite
        // the persisted location in kv with an unknown (empty) one.
        if (!ti.locationInitLoaded) continue;
        bool locationDirty = ti.base().nodeId &&
                             (ti.persistedNodeId != ti.base().nodeId || ti.persistedDiskIndex != ti.base().diskIndex);
        bool disabledDirty = ti.base().disabledTimestamp != ti.base().disabledPersistTimestamp;
        if (!locationDirty && !disabledDirty) continue;

        auto *chain = ri.chains().find(ti.base().chainId);
        if (!chain) continue;
        candidates.push_back({ti.base(), chain->chainVersion});
        candidates.back().info.disabledPersistTimestamp = candidates.back().info.disabledTimestamp;
        if (static_cast<int>(candidates.size()) >= state.config_.target_info_persist_batch()) break;
      }
    }

    if (candidates.empty()) {
      co_return Void{};
    }

    // The snapshot above is taken lock-free, so a candidate may be concurrently removed by
    // UpdateChain(REMOVE), whose txn clears the target record and erases the target from the
    // chain record. Blindly storing would then resurrect the record as an orphan in kv.
    // Instead of serializing with writerMu_ (too coarse: it would block heartbeats and admin
    // ops for the whole txn duration), validate inside the txn with conflict-adding
    // (non-snapshot) reads: fdb serializes us against the REMOVE txn, and if it commits first
    // our retried handler re-reads the up-to-date state and skips the removed target.
    auto handler = [&](kv::IReadWriteTransaction &txn) -> CoTryTask<std::vector<Candidate>> {
      // Local to the handler: a retried txn must re-validate from scratch.
      std::vector<Candidate> persisted;
      persisted.reserve(candidates.size());
      auto leaseRes = co_await state.store_.loadMgmtdLeaseInfo(txn);
      CO_RETURN_ON_ERROR(leaseRes);
      if (!leaseRes->has_value()) {
        XLOG_OP_INFO(*this, "no lease in kv, skip persisting");
        co_return persisted;
      }
      if ((*leaseRes)->primary.nodeId != state.selfId() || (*leaseRes)->leaseStart != expectedLeaseStart) {
        XLOG_OP_INFO(*this,
                     "lease changed while persisting, skip: primary={}, leaseStart={}, expected leaseStart={}",
                     (*leaseRes)->primary.nodeId,
                     (*leaseRes)->leaseStart,
                     expectedLeaseStart);
        co_return persisted;
      }

      // Candidates often share chains; read each chain at most once per txn attempt. The
      // read-conflict range on a chain key is established by the first read anyway.
      std::map<flat::ChainId, std::optional<flat::ChainInfo>> chainCache;
      for (const auto &candidate : candidates) {
        const auto &ti = candidate.info;
        // Chain version is the persisted generation of target membership. Validating it
        // catches REMOVE+ADD ABA even when the same target id becomes a member again.
        auto it = chainCache.find(ti.chainId);
        if (it == chainCache.end()) {
          auto chainRes = co_await state.store_.loadChainInfo(txn, ti.chainId, /*snapshot=*/false);
          CO_RETURN_ON_ERROR(chainRes);
          it = chainCache.emplace(ti.chainId, std::move(*chainRes)).first;
        }
        const auto &chain = it->second;
        if (!chain.has_value() || chain->chainVersion != candidate.chainVersion) {
          XLOG_OP_DBG(*this,
                      "chain {} of target {} changed while persisting (version {} -> {}), skip this round",
                      ti.chainId,
                      ti.targetId,
                      candidate.chainVersion.toUnderType(),
                      chain.has_value() ? chain->chainVersion.toUnderType() : 0);
          continue;
        }

        // The version check above is sufficient to avoid resurrecting records cleared by
        // UpdateChain(REMOVE): REMOVE clears the record, erases the in-memory target and bumps
        // chainVersion in one txn, so a removed candidate always fails the check. Do not
        // additionally require chain membership here: a target FORCE_REMOVEd from its chain
        // before its first persist (e.g. an EC resync backup target of an empty chain, gone
        // before any heartbeat reports its location) stays in memory with no kv record, and
        // skipping it would leave disabledPersistTimestamp forever behind, wedging
        // DisableTarget waiters.
        CO_RETURN_ON_ERROR(co_await state.store_.storeTargetInfo(txn, ti));
        persisted.push_back(candidate);
      }
      co_return persisted;
    };

    auto res = co_await withReadWriteTxn(state, std::move(handler));
    CO_RETURN_ON_ERROR(res);
    if (res->empty()) {
      co_return Void{};
    }

    auto writerLock = co_await state.coScopedLock<"PersistTargetInfo">();
    // Under writerMu_ the lease slot and MgmtdData are mutually consistent.
    auto leasePtr = state.loadLease();
    state.rcuUpdateData([&](MgmtdData &data) {
      if (leaseStartTs != data.leaseStartTs || leasePtr->bootstrapping || !leasePtr->lease ||
          leasePtr->lease->leaseStart != expectedLeaseStart) {
        // The lease changed while persisting: MgmtdTargetInfoLoader is (re)loading the
        // persisted info, do not clobber the freshly loaded data with our stale snapshot.
        XLOG_OP_INFO(*this, "lease changed while persisting, skip in-memory update");
        return;
      }
      auto steadyNow = SteadyClock::now();
      for (const auto &persisted : *res) {
        const auto &info = persisted.info;
        auto *target = data.routingInfo.getTargets().find(info.targetId);
        auto *chain = data.routingInfo.chains().find(info.chainId);
        if (!target || !target->locationInitLoaded || target->base().chainId != info.chainId || !chain ||
            chain->chainVersion != persisted.chainVersion) {
          // Removed after our txn committed. REMOVE's clear is serialized after our store by
          // fdb, or the target was removed and re-added; just skip the stale bookkeeping update.
          XLOG_OP_INFO(*this, "target {} changed while persisting, skip in-memory update", info.targetId);
          continue;
        }
        data.routingInfo.updateTarget(info.targetId, [&](auto &ti) {
          ti.persistedNodeId = info.nodeId;
          ti.persistedDiskIndex = info.diskIndex;
          // Only record what has been persisted, never write back disabledTimestamp itself:
          // the persisted* fields must reflect the kv content, while disabledTimestamp is
          // owned by heartbeat/DisableTarget.
          ti.base().disabledPersistTimestamp = info.disabledTimestamp;
          ti.importantInfoChangedTime = steadyNow;
          XLOG_OP_INFO(*this,
                       "TargetInfo of {} persisted, nodeId={}, diskIndex={}, disabledTimestamp={}",
                       info.targetId,
                       info.nodeId,
                       OptionalFmt(info.diskIndex),
                       info.disabledTimestamp);
        });
        state.hotData_.getOrCreateTarget(info.targetId).setSteadyTs(steadyNow);
        data.routingInfo.routingInfoChanged = true;
      }
    });

    co_return Void{};
  }
};
}  // namespace
MgmtdTargetInfoPersister::MgmtdTargetInfoPersister(MgmtdState &state)
    : state_(state) {}

CoTask<void> MgmtdTargetInfoPersister::run() {
  Op op;
  auto handler = [&]() -> CoTryTask<void> { CO_INVOKE_OP_INFO(op, "background", state_); };

  auto res = co_await doAsPrimary(state_, std::move(handler));
  if (res.hasError()) {
    if (res.error().code() == MgmtdCode::kNotPrimary)
      XLOG_OP_INFO(op, "self is not primary, skip");
    else
      XLOG_OP_ERR(op, "failed: {}", res.error());
  }
}
}  // namespace hf3fs::mgmtd
