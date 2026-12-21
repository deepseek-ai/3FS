#include "ConfigAdminAuth.h"

#include "common/serde/CallContext.h"
#include "common/utils/SemaphoreGuard.h"
#include "fbs/core/service/Rpc.h"

namespace hf3fs::core {

CoTryTask<void> ConfigAdminAuth::authorize(const HotUpdateConfigReq &req, serde::CallContext &ctx) {
  const auto cancellation = co_await folly::coro::co_current_cancellation_token;
  if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
  const Duration maxBudget = 5_s;
  const auto budget = std::min(maxBudget, ctx.remainingTime().value_or(maxBudget));
  if (budget <= Duration::zero()) co_return makeError(RPCCode::kRequestExpired);
  const auto deadline = RelativeTime::now() + budget;

  SemaphoreGuard slot(slots_);
  if (!slot.tryWait()) co_return makeError(RPCCode::kRequestRefused, "Too many config authentication requests");
  if (!validate_) co_return makeError(RPCCode::kConnectFailed, "Config admin validator unavailable");
  const auto peerIP = socketPeerIP(ctx);
  auto identity = co_await validate_(peerIP, req.userInfo, budget);
  if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
  if (ctx.isExpired()) co_return makeError(RPCCode::kRequestExpired);
  if (RelativeTime::now() >= deadline) co_return makeError(RPCCode::kTimeout);
  CO_RETURN_ON_ERROR(identity);
  const auto *node = std::get_if<flat::NodeId>(&*identity);
  const auto *uid = std::get_if<flat::Uid>(&*identity);
  XLOGF(CRITICAL,
        "Hot update config requested: source_ip={} uid={} node_id={} claimed_uid={} render={} update={:?}",
        peerIP ? folly::IPAddressV4::fromLong(peerIP).str() : "unknown",
        uid ? std::to_string(uid->toUnderType()) : "unknown",
        node ? std::to_string(node->toUnderType()) : "unknown",
        req.userInfo.uid.toUnderType(),
        req.render,
        req.update);
  co_return Void{};
}

CoTryTask<void> ConfigAdminAuth::authorize(const ShutdownReq &req, serde::CallContext &ctx) {
  const auto cancellation = co_await folly::coro::co_current_cancellation_token;
  if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
  const Duration maxBudget = 5_s;
  const auto budget = std::min(maxBudget, ctx.remainingTime().value_or(maxBudget));
  if (budget <= Duration::zero()) co_return makeError(RPCCode::kRequestExpired);
  const auto deadline = RelativeTime::now() + budget;

  SemaphoreGuard slot(slots_);
  if (!slot.tryWait()) co_return makeError(RPCCode::kRequestRefused, "Too many config authentication requests");
  if (!validate_) co_return makeError(RPCCode::kConnectFailed, "Config admin validator unavailable");
  const auto peerIP = socketPeerIP(ctx);
  auto identity = co_await validate_(peerIP, req.userInfo, budget);
  if (cancellation.isCancellationRequested()) co_return makeError(StatusCode::kInterrupted);
  if (ctx.isExpired()) co_return makeError(RPCCode::kRequestExpired);
  if (RelativeTime::now() >= deadline) co_return makeError(RPCCode::kTimeout);
  CO_RETURN_ON_ERROR(identity);
  const auto *node = std::get_if<flat::NodeId>(&*identity);
  const auto *uid = std::get_if<flat::Uid>(&*identity);
  XLOGF(CRITICAL,
        "Shutdown requested: source_ip={} uid={} node_id={} claimed_uid={} graceful={}",
        peerIP ? folly::IPAddressV4::fromLong(peerIP).str() : "unknown",
        uid ? std::to_string(uid->toUnderType()) : "unknown",
        node ? std::to_string(node->toUnderType()) : "unknown",
        req.userInfo.uid.toUnderType(),
        req.graceful);
  co_return Void{};
}

}  // namespace hf3fs::core
