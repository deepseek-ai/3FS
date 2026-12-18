#pragma once

#include <memory>
#include <optional>

#include "client/storage/StorageClient.h"

namespace hf3fs::storage::client::blob {

// The ReadOptions of the two fast-path rounds: transport checksum always on (the result
// checksum is combined client-side from the fragment reads, so every fragment must be
// verified first), and the retry time capped so failures fall back to the transaction
// path (which owns the full retry semantics) instead of retrying here for long.
inline ReadOptions fastPathReadOptions(ReadOptions options, Duration retryCap, const RetryOptions &clientRetry) {
  options.set_enableChecksum(true);
  if (retryCap == Duration::zero()) return options;
  // Zero fields mean "inherit the client-level config" (RetryOptions::mergeWith), so
  // resolve them first: the cap must only ever shorten the effective retry time, never
  // extend it past a client-level value smaller than the cap.
  auto retry = clientRetry.mergeWith(options.retry());
  if (retry.max_retry_time() == Duration::zero() || retry.max_retry_time() > retryCap) {
    retry.set_max_retry_time(retryCap);
  }
  // ExponentialBackoffRetry lifts the effective retry time back up to max_wait_time
  // (maxRetryTime_ = max(maxWaitTime_, maxRetryTime)), so the wait times must be capped
  // too or the cap above would be void whenever it is below the client max_wait_time.
  if (retry.max_wait_time() == Duration::zero() || retry.max_wait_time() > retry.max_retry_time()) {
    retry.set_max_wait_time(retry.max_retry_time());
  }
  if (retry.init_wait_time() == Duration::zero() || retry.init_wait_time() > retry.max_wait_time()) {
    retry.set_init_wait_time(retry.max_wait_time());
  }
  options.retry() = retry;
  return options;
}

// One entry per worker; in-flight reads keep their immutable options across replacement.
class FastReadOptionsCache {
 public:
  std::shared_ptr<const ReadOptions> get(const ReadOptions &options,
                                         Duration retryCap,
                                         const RetryOptions &clientRetry) {
    if (!entry_ || entry_->retryCap != retryCap || !sameValues(entry_->source, options) ||
        !sameValues(entry_->clientRetry, clientRetry)) {
      entry_.emplace(options, retryCap, clientRetry);
    }
    return entry_->value;
  }

 private:
  template <class T>
  static bool sameValues(const T &a, const T &b) {
    // RetryConfig derives from RetryOptions to provide different defaults.
    config::IConfig::ItemDiff diff;
    return a.diffWith(b, "", std::span(&diff, 1), 0) == 0;
  }

  struct Entry {
    Entry(const ReadOptions &options, Duration cap, const RetryOptions &retry)
        : source(options),
          clientRetry(retry),
          retryCap(cap),
          value(std::make_shared<const ReadOptions>(fastPathReadOptions(source, retryCap, clientRetry))) {}

    const ReadOptions source;
    const RetryOptions clientRetry;
    const Duration retryCap;
    std::shared_ptr<const ReadOptions> value;
  };
  std::optional<Entry> entry_;
};

}  // namespace hf3fs::storage::client::blob
