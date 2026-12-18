#include "MgmtdTargetInfoLoader.h"

#include "common/utils/OptionalUtils.h"
#include "core/utils/ServiceOperation.h"
#include "core/utils/runOp.h"
#include "mgmtd/service/MgmtdState.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {

#define OP_NAME "LoadTargetInfo"

struct Op : core::ServiceOperationWithMetric<"MgmtdService", OP_NAME, "bg"> {
  Op(SteadyTime &loadedLeaseStart)
      : loadedLeaseStart_(loadedLeaseStart) {}

  String toStringImpl() const final { return OP_NAME; }

  auto handle(MgmtdState &state) -> CoTryTask<void> {
    SteadyTime loadingLeaseStart;
    {
      CO_RETURN_ON_ERROR(co_await ensureSelfIsPrimary(state));

      auto dataPtr = state.loadData();
      if (loadedLeaseStart_ >= dataPtr->leaseStartTs) {
        co_return Void{};
      }

      loadingLeaseStart = dataPtr->leaseStartTs;
    }

    flat::TargetId startTid(0);
    for (;;) {
      auto handler = [&](kv::IReadOnlyTransaction &txn) -> CoTryTask<std::vector<flat::TargetInfo>> {
        return state.store_.loadTargetsFrom(txn, startTid);
      };

      auto res = co_await withReadOnlyTxn(state, std::move(handler));
      CO_RETURN_ON_ERROR(res);

      XLOG_OP_DBG(*this, "load {} targets starting from {}", res->size(), startTid);

      if (res->empty()) break;
      startTid = flat::TargetId(res->back().targetId + 1);

      CO_RETURN_ON_ERROR(co_await ensureSelfIsPrimary(state));

      {
        auto writerLock = co_await state.coScopedLock<"LoadTargetInfo">();
        {
          auto currentData = state.loadData();
          if (loadingLeaseStart != currentData->leaseStartTs) {
            co_return Void{};
          }
        }

        state.rcuUpdateData([&](MgmtdData &data) {
          if (loadingLeaseStart != data.leaseStartTs) {
            return;
          }
          for (auto &loaded : *res) {
            auto tid = loaded.targetId;
            if (!data.routingInfo.getTargets().find(tid)) {
              // Orphan record: the target is not in any chain (e.g. left behind by old
              // versions or races). Ignore it instead of tripping DFATAL in updateTarget.
              XLOG_OP_WARN(*this, "TargetInfo of {} found in kv but target does not exist, ignore", tid);
              continue;
            }
            auto updater = [this, loaded = std::move(loaded)](TargetInfo &ti) {
              ti.locationInitLoaded = true;
              ti.persistedNodeId = loaded.nodeId;
              ti.persistedDiskIndex = loaded.diskIndex;
              XLOG_OP_DBG(*this,
                          "TargetInfo of {} loaded, nodeId={}, diskIndex={}",
                          loaded.targetId,
                          loaded.nodeId,
                          OptionalFmt(loaded.diskIndex));
              if (!ti.base().nodeId) {
                ti.base().nodeId = loaded.nodeId;
                ti.base().diskIndex = loaded.diskIndex;
                XLOG_OP_DBG(*this, "Fill TargetInfo of {}", loaded.targetId);
              }
              // Merge with max semantics (same as the heartbeat path): heartbeats or
              // DisableTarget may have already set a newer disabledTimestamp in memory,
              // do not roll it back to the persisted (older) one.
              if (ti.base().disabledTimestamp < loaded.disabledTimestamp) {
                ti.base().disabled = loaded.disabled;
                ti.base().disabledTimestamp = loaded.disabledTimestamp;
              }
              ti.base().disabledPersistTimestamp = loaded.disabledPersistTimestamp;
            };
            data.routingInfo.updateTarget(tid, std::move(updater));
          }
        });
      }
    }

    CO_RETURN_ON_ERROR(co_await ensureSelfIsPrimary(state));

    {
      auto writerLock = co_await state.coScopedLock<"LoadTargetInfo">();
      {
        auto currentData = state.loadData();
        if (loadingLeaseStart != currentData->leaseStartTs) {
          co_return Void{};
        }
      }

      state.rcuUpdateData([&](MgmtdData &data) {
        if (loadingLeaseStart != data.leaseStartTs) {
          return;
        }
        std::vector<flat::TargetId> targetIds;
        targetIds.reserve(data.routingInfo.getTargets().size());
        for (const auto &[tid, _] : data.routingInfo.getTargets()) {
          targetIds.push_back(tid);
        }
        for (auto tid : targetIds) {
          auto updater = [this](TargetInfo &ti) {
            if (!ti.locationInitLoaded) {
              ti.locationInitLoaded = true;
              XLOG_OP_DBG(*this, "TargetInfo of {} not found in kv", ti.base().targetId);
            }
          };
          data.routingInfo.updateTarget(tid, std::move(updater));
        }
      });
      // Incomplete scans must remain retryable, even if the same lease recovers.
      loadedLeaseStart_ = loadingLeaseStart;
    }

    co_return Void{};
  }

  SteadyTime &loadedLeaseStart_;
};
}  // namespace
MgmtdTargetInfoLoader::MgmtdTargetInfoLoader(MgmtdState &state)
    : state_(state) {}

CoTask<void> MgmtdTargetInfoLoader::run() {
  Op op(loadedLeaseStart);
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
