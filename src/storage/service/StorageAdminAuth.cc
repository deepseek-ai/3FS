#include "common/utils/SemaphoreGuard.h"
#include "core/service/RegisteredPeer.h"
#include "storage/service/Components.h"
#include "storage/service/StorageOperator.h"

namespace hf3fs::storage {

std::optional<flat::NodeId> StorageOperator::registeredStoragePeer(const serde::CallContext &ctx) const {
  const auto peerIP = core::socketPeerIP(ctx);
  if (peerIP == 0) return std::nullopt;
  auto mgmtd = components_.mgmtdClient.load();
  if (!mgmtd) return std::nullopt;
  auto routing = mgmtd->getRoutingInfo();
  if (!routing || !routing->raw()) return std::nullopt;
  return core::findRegisteredStoragePeer(peerIP, *routing->raw());
}

CoTryTask<StorageOperator::AdminIdentity> StorageOperator::validateAdmin(const flat::UserInfo &user,
                                                                         serde::CallContext &ctx) {
  const auto &auth = config_.admin_auth();
  if (!auth.enabled()) {
    co_return AdminIdentity{.uid = user.uid, .storageNode = std::nullopt};
  }
  auto cancellation = co_await folly::coro::co_current_cancellation_token;
  if (cancellation.isCancellationRequested()) {
    co_return makeError(StatusCode::kInterrupted, "Storage admin authentication canceled");
  }
  if (ctx.isExpired()) {
    co_return makeError(RPCCode::kRequestExpired, "Storage admin request expired before authentication");
  }
  if (auto nodeId = registeredStoragePeer(ctx)) {
    if (cancellation.isCancellationRequested()) {
      co_return makeError(StatusCode::kInterrupted, "Storage admin authentication canceled");
    }
    if (ctx.isExpired()) {
      co_return makeError(RPCCode::kRequestExpired, "Storage admin request expired during peer validation");
    }
    co_return AdminIdentity{.uid = {}, .storageNode = nodeId};
  }
  if (user.token.empty()) {
    co_return makeError(StatusCode::kAuthenticationFail, "Storage admin operation requires a user token");
  }

  auto start = RelativeTime::now();
  auto budget = auth.timeout();
  if (auto remaining = ctx.remainingTime()) {
    budget = std::min(budget, *remaining);
  }
  if (budget <= Duration::zero()) {
    co_return makeError(RPCCode::kRequestExpired, "Storage admin request expired before authentication");
  }

  // Do not queue unbounded authentication work or hold target/disk locks while awaiting mgmtd.
  SemaphoreGuard slot(adminAuthSemaphore_);
  if (!slot.tryWait()) {
    co_return makeError(RPCCode::kRequestRefused, "Too many storage admin authentication requests");
  }
  auto mgmtd = components_.mgmtdClient.load();
  if (!mgmtd) {
    co_return makeError(RPCCode::kConnectFailed, "Mgmtd client is unavailable for storage admin authentication");
  }
  auto result = co_await mgmtd->validateStorageAdmin(user, budget);
  if (cancellation.isCancellationRequested()) {
    co_return makeError(StatusCode::kInterrupted, "Storage admin authentication canceled");
  }
  // A successful but late reply must never authorize a mutation after its request budget.
  if (ctx.isExpired()) {
    co_return makeError(RPCCode::kRequestExpired, "Storage admin request expired during authentication");
  }
  if (RelativeTime::now() - start >= budget) {
    co_return makeError(RPCCode::kTimeout, "Storage admin authentication timed out");
  }
  CO_RETURN_ON_ERROR(result);
  co_return AdminIdentity{.uid = result->uid, .storageNode = std::nullopt};
}

}  // namespace hf3fs::storage
