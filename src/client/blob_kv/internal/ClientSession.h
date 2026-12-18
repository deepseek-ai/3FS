#pragma once

#include <algorithm>
#include <chrono>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>

#include "client/mgmtd/IMgmtdClientForClient.h"

namespace hf3fs::blob_kv::internal {

/// Establish the initial client session across transient mgmtd failures.
/// Subsequent renewals are handled by MgmtdClientForClient's background task.
inline CoTryTask<void> establishClientSession(client::IMgmtdClientForClient &mgmtdClient) {
  auto retryInterval = std::chrono::milliseconds(10);
  constexpr auto maxRetryInterval = std::chrono::milliseconds(1000);
  Result<Void> result = Void{};
  for (int retryCount = 0; retryCount < 40; ++retryCount) {
    result = co_await mgmtdClient.extendClientSession();
    if (result) break;
    XLOGF(CRITICAL, "Try to establish client session failed: {}\nretryCount: {}", result.error(), retryCount);
    co_await folly::coro::sleep(retryInterval);
    retryInterval = std::min(2 * retryInterval, maxRetryInterval);
  }
  co_return result;
}

}  // namespace hf3fs::blob_kv::internal
