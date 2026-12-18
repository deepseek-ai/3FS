#pragma once

#include <folly/experimental/coro/CurrentExecutor.h>
#include <optional>
#include <span>

#include "meta_cache_directory/client/Writer.h"

namespace hf3fs::meta_cache_directory::test {

struct CommitResult {
  CommitOutcome outcome = CommitOutcome::NoEffect;
  std::optional<uint64_t> version;
  Status commitStatus = Status::OK;
};

// Drives one plain FDBTransaction through the two Writer phases the way
// TrackedTransaction::commit does in production: prepare (fence read conflicts
// + batched begin), permit check, the business commit owned through its
// terminal outcome, then complete.
//
// This deliberately mirrors TrackedTransaction instead of using it: Writer
// tests need what TrackedTransaction hides behind a plain Result<void> (the
// CommitOutcome and the committed version), a hand-built dependency set that
// is independent of any key policy, and fault-injecting transaction subclasses
// (lost commit replies, delayed commits) that TrackedTransaction cannot wrap.
// Code paths that only need the production behaviour use TrackedTransaction.
inline CoTask<CommitResult> commitWith(client::Writer &writer,
                                       kv::IReadWriteTransaction &transaction,
                                       std::span<const Dependency> dependencies) {
  CommitResult result;
  auto cancellation = co_await folly::coro::co_current_cancellation_token;
  if (cancellation.isCancellationRequested()) {
    result.commitStatus = Status(TransactionCode::kCanceled);
    co_return result;
  }
  auto attempt = co_await writer.prepare(transaction, dependencies);
  Status status = attempt ? Status::OK : attempt.error();
  if (attempt && !attempt->permitsValid()) {
    status = Status(TransactionCode::kRetryable, "write permit expired before commit");
  }
  if (status.isOK() && cancellation.isCancellationRequested()) status = Status(TransactionCode::kCanceled);

  if (!status.isOK()) {
    if (attempt) co_await writer.abandon(std::move(*attempt));
    result.commitStatus = status;
    auto canceled = co_await transaction.cancel();
    if (!canceled) XLOGF(WARN, "Cache write transaction cancellation failed: {}", canceled.error());
    co_return result;
  }

  auto committed = co_await folly::coro::co_withCancellation(folly::CancellationToken{}, transaction.commit());
  result.outcome = co_await writer.complete(std::move(*attempt), transaction, committed);
  if (!committed) result.commitStatus = committed.error();
  if (result.outcome == CommitOutcome::Committed) {
    auto version = transaction.getCommittedVersionResult();
    if (version && *version >= 0) result.version = uint64_t(*version);
  }
  co_return result;
}

}  // namespace hf3fs::meta_cache_directory::test
