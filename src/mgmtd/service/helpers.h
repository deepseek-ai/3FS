#include <atomic>
#include <folly/experimental/coro/Sleep.h>

#include "MgmtdConfig.h"
#include "MgmtdOperator.h"
#include "MgmtdState.h"
#include "common/kv/WithTransaction.h"
#include "core/utils/ServiceOperation.h"

#define RECORD_LATENCY(latency)                                                                                       \
  auto FB_ANONYMOUS_VARIABLE(guard) = folly::makeGuard([lat = &(latency), begin = std::chrono::steady_clock::now()] { \
    lat->addSample(std::chrono::steady_clock::now() - begin);                                                         \
  })

namespace hf3fs::mgmtd {
template <typename T>
inline T nextVersion(T version) {
  auto v = version + 1;
  return T(v);
}

CoTryTask<Void> ensureSelfIsPrimary(MgmtdState &state);

template <typename Handler>
inline std::invoke_result_t<Handler> doAsPrimary(MgmtdState &state, Handler &&handler) {
  auto ret = co_await ensureSelfIsPrimary(state);
  CO_RETURN_ON_ERROR(ret);
  co_return co_await handler();
}

// Records MgmtdService.RoutingInfoVersionBumpCount with instance=ctx.getOpName() and
// tag="{storage|memory}-{bumped version}" so version bumps can be attributed to their
// trigger (background BumpRoutingInfoVersion/UpdateChains vs admin ops etc.) on monitor.
void recordRoutingInfoVersionBump(const core::ServiceOperation &ctx, bool stored, flat::RoutingInfoVersion version);

void updateMemoryRoutingInfo(RoutingInfo &alreadyLockedRoutingInfo, core::ServiceOperation &ctx);

template <typename Handler>
inline CoTask<void> updateMemoryRoutingInfo(MgmtdState &state, core::ServiceOperation &ctx, Handler &&handler) {
  state.rcuUpdateData([&](MgmtdData &data) {
    updateMemoryRoutingInfo(data.routingInfo, ctx);
    handler(data.routingInfo);
  });
  co_return;
}

CoTask<void> updateMemoryRoutingInfo(MgmtdState &state, core::ServiceOperation &ctx);

// With expectSelfPrimary, every attempt checks that the stored lease is still ours and is the lease
// the written data was computed under: `expectedLeaseStart`, or by default the lease of the current
// MgmtdData, captured once before the first attempt (writers hold writerMu_, so the data cannot be
// republished under a new lease meanwhile). Without this, an attempt stuck across a failover and
// back could commit values computed in an earlier lease over the newer ones in FDB.
template <typename Handler, typename Result = std::invoke_result_t<Handler, kv::IReadWriteTransaction &>>
inline Result withReadWriteTxn(MgmtdState &state,
                               Handler &&handler,
                               bool expectSelfPrimary = true,
                               std::optional<UtcTime> expectedLeaseStart = std::nullopt) {
  int maxRetryTimes = state.config_.retry_times_on_txn_errors();
  constexpr auto retryInterval = std::chrono::milliseconds(1000);
  auto strategy = state.createRetryStrategy();
  if (expectSelfPrimary && !expectedLeaseStart) {
    expectedLeaseStart = state.loadData()->leaseStart;
  }
  // The strategy already retried the retryable errors; this outer loop gives an attempt that ran
  // out of them a fresh transaction. Errors that cannot succeed on a fresh attempt -- e.g. a
  // transaction, key or value beyond the FDB limits -- are returned at once instead of being
  // retried forever, which only keeps writerMu_ (heartbeats need it too) held.
  for (int i = 0;; ++i) {
    auto res = co_await kv::WithTransaction(strategy).run(
        state.env_->kvEngine()->createReadWriteTransaction(),
        [&](kv::IReadWriteTransaction &txn) -> Result {
          if (expectSelfPrimary && state.config_.validate_lease_on_write()) {
            CO_RETURN_ON_ERROR(
                co_await state.store_.ensureLeaseValid(txn, state.selfId(), state.utcNow(), expectedLeaseStart));
          }
          co_return co_await handler(txn);
        });
    if (res || i == maxRetryTimes || !kv::TransactionHelper::isRetryable(res.error(), /*allowMaybeCommitted=*/true))
      co_return res;
    XLOGF(CRITICAL, "Transaction failed: {}\nretryCount: {}", res.error(), i);
    co_await folly::coro::sleep(retryInterval);
  }
}

template <typename Handler, typename Result = std::invoke_result_t<Handler, kv::IReadOnlyTransaction &>>
inline Result withReadOnlyTxn(MgmtdState &state, Handler &&handler) {
  auto strategy = state.createRetryStrategy();
  co_return co_await kv::WithTransaction(strategy).run(
      state.env_->kvEngine()->createReadonlyTransaction(),
      [&](kv::IReadOnlyTransaction &txn) -> Result { co_return co_await handler(txn); });
}

template <typename Handler>
inline CoTryTask<void> updateStoredRoutingInfo(MgmtdState &state, core::ServiceOperation &ctx, Handler &&handler) {
  auto dataPtr = state.loadData();
  auto nextv = nextVersion(dataPtr->routingInfo.routingInfoVersion);
  auto res = co_await withReadWriteTxn(
      state,
      [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
        CO_RETURN_ON_ERROR(co_await state.store_.storeRoutingInfoVersion(txn, nextv));
        XLOG_OP_INFO(ctx, "RoutingInfo: bump storage version to {}", nextv);
        co_return co_await handler(txn);
      },
      /*expectSelfPrimary=*/true,
      dataPtr->leaseStart);
  // Record after the transaction succeeds so retried transactions are not double counted.
  if (res) recordRoutingInfoVersionBump(ctx, /*stored=*/true, nextv);
  co_return res;
}

CoTryTask<void> updateStoredRoutingInfo(MgmtdState &state, core::ServiceOperation &ctx);

#define logAndUpdateStoredRoutingInfo(state, ctx, ...)                                    \
  [&]() -> CoTryTask<void> {                                                              \
    XLOGF(INFO, "Updating stored routing info ...");                                      \
    co_return co_await updateStoredRoutingInfo((state), (ctx)__VA_OPT__(, ) __VA_ARGS__); \
  }()

flat::TargetInfo makeTargetInfo(flat::ChainId chainId, const flat::ChainTargetInfo &info);

Result<Void> updateSelfConfig(MgmtdState &state, const flat::ConfigInfo &cfg);

using MgmtdStub = mgmtd::IMgmtdServiceStub;
using MgmtdStubFactory = stubs::IStubFactory<MgmtdStub>;

Result<std::vector<flat::TagPair>> updateTags(core::ServiceOperation &op,
                                              flat::SetTagMode mode,
                                              const std::vector<flat::TagPair> &oldTags,
                                              const std::vector<flat::TagPair> &updates);
}  // namespace hf3fs::mgmtd
