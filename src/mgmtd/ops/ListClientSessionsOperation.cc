#include "ListClientSessionsOperation.h"

#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
CoTryTask<ListClientSessionsRsp> ListClientSessionsOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));

  ListClientSessionsRsp rsp;

  if (req.onlyHeartbeats) {
    // Lightweight mode: only return clientId + lastExtend.
    // Only locks client session shards (no data_ lock), avoiding contention with
    // high-frequency writers like ExtendClientSession.
    auto handler = [&]() -> CoTryTask<void> {
      rsp.sessions.reserve(ShardedClientSessionMap::kInitialTotalCapacity);
      for (size_t shard = 0; shard < ShardedClientSessionMap::kShardCount; ++shard) {
        auto clientSessionMap = co_await state.clientSessionMap_.coSharedLockShard<"ListClientSessions">(shard);
        for (const auto &entry : *clientSessionMap) {
          flat::ClientSession s;
          s.clientId = entry.second.base().clientId;
          s.lastExtend = entry.second.base().lastExtend;
          rsp.sessions.emplace_back(std::move(s));
        }
      }
      co_return Void{};
    };
    CO_RETURN_ON_ERROR(co_await doAsPrimary(state, std::move(handler)));
  } else {
    // Full mode: return all session data + referencedTags (used by CLI).
    const auto bootstrappingLength = state.config_.bootstrapping_length().asUs();
    auto handler = [&]() -> CoTryTask<void> {
      auto dataPtr = state.loadData();
      rsp.bootstrapping = dataPtr->leaseStartTs + bootstrappingLength > SteadyClock::now();
      rsp.sessions.reserve(ShardedClientSessionMap::kInitialTotalCapacity);
      for (size_t shard = 0; shard < ShardedClientSessionMap::kShardCount; ++shard) {
        auto clientSessionMap = co_await state.clientSessionMap_.coSharedLockShard<"ListClientSessions">(shard);
        for (const auto &entry : *clientSessionMap) {
          rsp.sessions.emplace_back(entry.second.base());
        }
      }

      for (const auto &session : rsp.sessions) {
        if (auto uuidRes = Uuid::fromHexString(session.clientId); uuidRes.hasError()) {
          XLOG_OP_WARN(*this,
                       "ClientId not valid hex uuid. id: {}. session: {}",
                       session.clientId,
                       serde::toJsonString(session));
        }

        const auto &universalId = session.universalId;
        if (!rsp.referencedTags.contains(universalId)) {
          rsp.referencedTags[universalId] = dataPtr->universalTagsMap.contains(universalId)
                                                ? dataPtr->universalTagsMap.at(universalId)
                                                : std::vector<flat::TagPair>{};
        }
      }
      co_return Void{};
    };
    CO_RETURN_ON_ERROR(co_await doAsPrimary(state, std::move(handler)));
  }

  co_return rsp;
}
}  // namespace hf3fs::mgmtd
