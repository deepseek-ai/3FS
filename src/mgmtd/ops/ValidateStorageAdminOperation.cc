#include "ValidateStorageAdminOperation.h"

#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>

#include "common/kv/WithTransaction.h"
#include "common/kv/mem/MemKVEngine.h"
#include "core/service/RegisteredPeer.h"
#include "fdb/HybridKvEngine.h"
#include "mgmtd/service/MgmtdConfig.h"

namespace hf3fs::mgmtd {
namespace {

template <class Handler>
auto readAdminData(MgmtdState &state,
                   Duration budget,
                   Handler handler) -> std::invoke_result_t<Handler, kv::IReadOnlyTransaction &> {
  const auto deadline = RelativeTime::now() + std::min(state.config_.storage_admin_validation_timeout(), budget);
  const auto cancellation = co_await folly::coro::co_current_cancellation_token;

  // This read is independent of leadership and deliberately ignores authenticate:
  // node membership and administrator credentials both require current control records.
  auto *engine = state.env_->kvEngine().get();
  if (auto *hybrid = dynamic_cast<kv::HybridKvEngine *>(engine)) {
    engine = &hybrid->controlEngine();
  } else if (!dynamic_cast<kv::MemKVEngine *>(engine)) {
    co_return makeError(StatusCode::kNotImplemented, "Admin validation requires a fresh-read KV engine");
  }
  auto txn = engine->createReadonlyTransaction();
  if (!txn) co_return makeError(TransactionCode::kFailed, "Cannot create admin validation transaction");

  // Transient transaction errors are retried through the transaction's reset hook, so every
  // attempt reads the control records at a fresh read version.
  auto readAttempt = [&](kv::IReadOnlyTransaction &txn) -> std::invoke_result_t<Handler, kv::IReadOnlyTransaction &> {
    if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
    if (RelativeTime::now() >= deadline) {
      co_return makeError(RPCCode::kTimeout, "Admin validation deadline expired");
    }
    co_return co_await handler(txn);
  };
  // A pending FDB read only wakes on cancellation when the transaction itself is canceled. When the read finishes
  // first, collectAnyNoDiscard cancels the timer and joins both tasks before destroying their transaction.
  auto watchdog = [&]() -> CoTask<bool> {
    const auto remaining = std::max(deadline - RelativeTime::now(), Duration::zero());
    auto timer =
        co_await folly::coro::co_awaitTry(folly::coro::sleep(std::chrono::ceil<std::chrono::milliseconds>(remaining)));
    if (timer.template hasException<OperationCancelled>() && !cancellation.isCancellationRequested()) co_return false;
    IGNORE_RESULT(co_await txn->cancel());
    co_return true;
  };
  auto retry = kv::WithTransaction(state.createRetryStrategy());
  auto [read, timedOut] = co_await folly::coro::collectAnyNoDiscard(retry.run(*txn, readAttempt), watchdog());
  if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
  if (!timedOut.hasValue() || *timedOut || RelativeTime::now() >= deadline) {
    co_return makeError(RPCCode::kTimeout, "Admin validation deadline expired");
  }
  if (read.template hasException<OperationCancelled>()) co_return makeError(StatusCode::kInterrupted);
  if (read.hasException()) co_return makeError(TransactionCode::kFailed, "Admin validation read failed");
  co_return std::move(read).value();
}

CoTryTask<flat::Uid> validateAdminToken(MgmtdState &state, const flat::UserInfo &user, Duration budget) {
  return readAdminData(state, budget, [&](kv::IReadOnlyTransaction &txn) -> CoTryTask<flat::Uid> {
    bool readonly = false;
    auto owner = co_await state.userStore_.getUserUncached(txn, user.token, &readonly);
    CO_RETURN_ON_ERROR(owner);
    if (!owner->admin || readonly) {
      co_return makeError(MgmtdCode::kNotAdmin, "Operation requires a writable administrator token");
    }
    co_return owner->uid;
  });
}

}  // namespace

CoTryTask<ValidateStorageAdminRsp> ValidateStorageAdminOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  auto uid = co_await validateAdminToken(state, req.user, state.config_.storage_admin_validation_timeout());
  CO_RETURN_ON_ERROR(uid);
  co_return ValidateStorageAdminRsp::create(*uid);
}

CoTryTask<core::ConfigAdminAuth::Identity> authorizeConfigUpdate(MgmtdState &state,
                                                                 uint32_t peerIP,
                                                                 const flat::UserInfo &user,
                                                                 Duration budget) {
  const auto deadline = RelativeTime::now() + budget;
  if (core::canIdentifyServiceHost(peerIP)) {
    // Followers may still hold routing data from a previous lease. All replicas can
    // confirm the registered endpoints in the control store at a fresh read version.
    auto findNode = [&](kv::IReadOnlyTransaction &txn) -> CoTryTask<std::optional<flat::NodeId>> {
      auto nodes = co_await state.store_.loadAllNodes(txn);
      CO_RETURN_ON_ERROR(nodes);
      for (const auto &node : *nodes) {
        if (core::matchesRegisteredServicePeer(peerIP, node)) co_return std::optional(node.nodeId);
      }
      co_return std::nullopt;
    };
    auto node = co_await readAdminData(state, budget, findNode);
    if (node && node->has_value()) co_return core::ConfigAdminAuth::Identity{**node};
  }
  // A missing match or a failed registry read grants no exemption. Use a separate
  // transaction for the token so a failed range read cannot poison the fallback.
  const auto cancellation = co_await folly::coro::co_current_cancellation_token;
  if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
  const auto remaining = deadline - RelativeTime::now();
  if (remaining <= Duration::zero()) co_return makeError(RPCCode::kTimeout, "Config authorization deadline expired");
  if (user.token.empty()) {
    co_return makeError(StatusCode::kAuthenticationFail, "Hot config updates require an administrator token");
  }
  auto uid = co_await validateAdminToken(state, user, remaining);
  CO_RETURN_ON_ERROR(uid);
  co_return core::ConfigAdminAuth::Identity{*uid};
}
}  // namespace hf3fs::mgmtd
