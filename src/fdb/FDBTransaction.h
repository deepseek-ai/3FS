#pragma once

#include <atomic>
#include <cstdint>
#include <folly/synchronization/DelayedInit.h>
#include <optional>
#include <string_view>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Status.h"
#include "fdb/FDB.h"

namespace hf3fs::kv {

namespace detail {
template <auto op>
struct OpWrapper;
}  // namespace detail

// What one commit attempt may have done to the database.
enum class CommitOutcome { NoEffect, Committed, Unknown };

// Classifies the result of one commit() call, never the history of a logical
// request. Before commit was started nothing reached the database. Once it was
// started, only the engine's own rejections prove that it had no effect;
// cancellation, transport errors and unknown results leave the outcome open.
CommitOutcome classifyCommitOutcome(const Result<Void> &result, bool commitStarted);

class FDBTransaction : public IReadWriteTransaction {
 public:
  // Wraps an already created native transaction; a creation error it carries is
  // reported by the first operation, exactly like a failed lazy creation.
  FDBTransaction(fdb::Transaction &&tr)
      : creationError_(tr.error()),
        errcode_(0) {
    tr_.try_emplace(std::move(tr));
  }

  // Lazy: the native transaction is created on first use, so a transaction that
  // never reaches FDB (e.g. a cache hit) costs nothing beyond this object.
  explicit FDBTransaction(std::shared_ptr<fdb::DB> db)
      : db_(std::move(db)),
        errcode_(0) {}

  // Read operations
  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override;
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override;
  CoTryTask<std::optional<String>> get(std::string_view key) override;
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override;

  CoTryTask<void> cancel() override;

  CoTryTask<void> addReadConflict(std::string_view key) override;
  CoTryTask<void> addReadConflictRange(std::string_view begin, std::string_view end) override;

  // Write operations
  CoTryTask<void> set(std::string_view key, std::string_view value) override;
  CoTryTask<void> clear(std::string_view key) override;

  CoTryTask<void> setVersionstampedKey(std::string_view key, uint32_t offset, std::string_view value) override;
  CoTryTask<void> setVersionstampedValue(std::string_view key, std::string_view value, uint32_t offset) override;

  CoTryTask<void> clearRange(std::string_view begin, std::string_view end);  // only used in test.

  CoTryTask<void> commit() override;
  void reset() override;

  // The only tunable applied after construction; it caps the backoff of onError().
  // Safe to call at any time, but must not race the first operation.
  Result<Void> setMaxRetryDelay(Duration delay);
  virtual CoTask<bool> onError(fdb_error_t errcode);

  // Lets every attempt's first read also request its read version, for callers
  // that read the version after their reads (see fdb::Transaction). Like
  // setMaxRetryDelay(), it must not race the first operation.
  void prefetchReadVersionOnRead();
  bool prefetchesReadVersionOnRead() const { return prefetchReadVersion_; }

  // Cached per attempt; identifies the snapshot, not whether it has timed out.
  CoTryTask<int64_t> getReadVersion() override;
  int64_t getCommittedVersion() override;
  void setReadVersion(int64_t version) override;

  CoTryTask<void> addWriteConflictRange(std::string_view begin, std::string_view end) override;
  Result<int64_t> getCommittedVersionResult() override;

  fdb_error_t errcode() const { return errcode_; }

 protected:
  // Lets a subclass take over a transaction created by a plain kv engine, so
  // that the engine's choice of FDB client (and thus client thread) is kept.
  // Like reset(), onError() and commit(), moving requires that no read or
  // mutation is in flight. Concurrent first reads/mutations are safe.
  explicit FDBTransaction(FDBTransaction &&other) noexcept;

 private:
  friend class TestFDBTransaction;
  friend class TestLazyFDBTransaction;
  // Every operation goes through the wrapper, which calls prepare() first.
  template <auto op>
  friend struct detail::OpWrapper;
  static Status testFDBError(int errCode, bool commit);

  // Creates the native transaction once and reports its creation error, if any.
  fdb_error_t prepare();

  std::shared_ptr<fdb::DB> db_;               // only for lazy construction
  std::atomic<int64_t> maxRetryDelayMs_{-1};  // < 0: FDB default
  folly::DelayedInit<fdb::Transaction> tr_;
  fdb_error_t creationError_ = 0;     // written once by prepare(), published by tr_
  bool prefetchReadVersion_ = false;  // applied by prepare() when still lazy
  std::atomic<fdb_error_t> errcode_;
  bool commitSucceeded_ = false;
};

}  // namespace hf3fs::kv
