#include "MgmtdClientSessionsChecker.h"

#include <array>

#include "core/utils/ServiceOperation.h"
#include "core/utils/runOp.h"
#include "mgmtd/service/MgmtdState.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {
struct Op : core::ServiceOperationWithMetric<"MgmtdService", "CheckClientSessions", "bg"> {
  String toStringImpl() const final { return "CheckClientSessions"; }
  auto handle(MgmtdState &state) -> CoTryTask<void> {
    auto timeout = state.config_.client_session_timeout().asUs();
    auto now = SteadyClock::now();

    std::array<std::vector<String>, ShardedClientSessionMap::kShardCount> timeoutedClients;
    for (size_t shard = 0; shard < ShardedClientSessionMap::kShardCount; ++shard) {
      auto clientSessionMap = co_await state.clientSessionMap_.coSharedLockShard<"CheckClientSessions">(shard);
      for (const auto &[clientId, sessionData] : *clientSessionMap) {
        if (sessionData.ts() + timeout < now) timeoutedClients[shard].push_back(clientId);
      }
    }

    std::vector<String> timeoutedClientIds;
    for (const auto &clients : timeoutedClients) {
      timeoutedClientIds.insert(timeoutedClientIds.end(), clients.begin(), clients.end());
    }

    if (!timeoutedClientIds.empty()) {
      XLOG_OP_INFO(*this, "remove timeouted client sessions [{}]", fmt::join(timeoutedClientIds, ","));

      for (size_t shard = 0; shard < ShardedClientSessionMap::kShardCount; ++shard) {
        if (timeoutedClients[shard].empty()) continue;

        auto clientSessionMap = co_await state.clientSessionMap_.coLockShard<"CheckClientSessions">(shard);
        for (const auto &clientId : timeoutedClients[shard]) {
          auto it = clientSessionMap->find(clientId);
          if (it != clientSessionMap->end() && it->second.ts() + timeout < now) {
            clientSessionMap->erase(it);
          }
        }
      }
    }
    co_return Void{};
  }
};
}  // namespace

MgmtdClientSessionsChecker::MgmtdClientSessionsChecker(MgmtdState &state)
    : state_(state) {}

CoTask<void> MgmtdClientSessionsChecker::check() {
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
