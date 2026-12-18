#pragma once

#include <algorithm>
#include <chrono>
#include <string_view>

#include "client/blob_kv/Deadline.h"
#include "client/storage/StorageClient.h"

namespace hf3fs::blob_kv {

template <typename Options>
Result<Options> makeRetryOptionsForDispatch(Deadline deadline,
                                            const hf3fs::storage::client::RetryOptions &configured,
                                            std::string_view nextStep) {
  auto retry = configured;
  if (retry.init_wait_time() == Duration::zero() || retry.max_wait_time() == Duration::zero() ||
      retry.max_retry_time() == Duration::zero()) {
    return makeError(StorageClientCode::kBadConfig,
                     fmt::format("{} requires concrete non-zero StorageClient retry durations: "
                                 "init_wait_time={}, max_wait_time={}, max_retry_time={}",
                                 nextStep,
                                 retry.init_wait_time(),
                                 retry.max_wait_time(),
                                 retry.max_retry_time()));
  }

  if (auto remaining = deadline.remaining()) {
    // StorageClient truncates retry durations to milliseconds. Do not dispatch
    // when less than one usable millisecond remains.
    auto remainingMs = remaining->asMs();
    if (remainingMs <= std::chrono::milliseconds::zero()) {
      return makeError(deadlineExceeded(nextStep));
    }
    auto cap = Duration(remainingMs);
    retry.set_init_wait_time(std::min(retry.init_wait_time(), cap));
    retry.set_max_wait_time(std::min(retry.max_wait_time(), cap));
    retry.set_max_retry_time(std::min(retry.max_retry_time(), cap));
  }

  Options options;
  options.retry() = std::move(retry);
  return options;
}

}  // namespace hf3fs::blob_kv
