#pragma once

#include <folly/CancellationToken.h>
#include <utility>

#include "common/utils/Coroutine.h"

namespace hf3fs {

// Link a long-lived task to its parent with one callback. Descendants register
// callbacks on the task-local state instead of contending on the parent. The
// task must not already have an explicit cancellation-token override.
template <typename T>
CoTask<T> withIsolatedCancellation(CoTask<T> task) {
  folly::CancellationSource local;
  folly::CancellationCallback link(co_await folly::coro::co_current_cancellation_token,
                                   [&local] { local.requestCancellation(); });
  // Destruction removes the link before releasing local, including exceptions
  // and a parent cancellation racing task completion.
  co_return co_await folly::coro::co_withCancellation(local.getToken(), std::move(task));
}

}  // namespace hf3fs
