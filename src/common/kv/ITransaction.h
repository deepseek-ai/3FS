#pragma once

#include <atomic>
#include <cstdint>
#include <folly/Utility.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <string_view>
#include <vector>

#include "common/kv/KeyPrefix.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/String.h"
#include "common/utils/Transform.h"

namespace hf3fs::kv {

// - The metadata version key "\xff/metadataVersion" is a key intended to help layers deal with hot keys. The value of
// this key is sent to clients along with the read version from the proxy, so a client can read its value without
// communicating with a storage server. The value of this key can only be set with SetVersionStampValue operations.
// - fdbdr will always capture changes to this key, regardless of the specified range for the DR.
// - Restore will set this key right before a restore is complete.
// - Calling setVersion on a transaction does not include the value of the metadataVersionKey, so a cache of recent
// version to metadataVersion mappings are kept in the database context. This is useful when caching read versions from
// one transaction and calling setVersion on a different transaction to avoid waiting for read version there.
static constexpr std::string_view kMetadataVersionKey = "\xff/metadataVersion";

// A versionstamp is a 10 byte, unique, monotonically (but not sequentially) increasing value for each committed
// transaction. The first 8 bytes are the committed version of the database (serialized in big-endian order). The last
// 2 bytes are monotonic in the serialization order for transactions (serialized in big-endian order).
using Versionstamp = std::array<uint8_t, 10>;
static_assert(sizeof(Versionstamp) == 10);

class IReadOnlyTransaction {
 public:
  virtual ~IReadOnlyTransaction() = default;

  virtual void setReadVersion(int64_t version) = 0;

  virtual CoTryTask<int64_t> getReadVersion() = 0;

  // Hooks of a transaction whose point reads feed a shared cache; inert elsewhere.
  // Cached values may stand in for this attempt's reads, and its reads may be
  // admitted, until the attempt can observe its own writes or has ended.
  virtual bool cacheUsable() const { return true; }
  // Ordinary point reads are admitted automatically. A reader stops that for the
  // rest of the attempt, e.g. after seeing a write in flight on one of its keys.
  virtual void disableCacheFill() {}
  virtual bool cacheFillAllowed() const { return true; }

  virtual CoTryTask<std::optional<String>> snapshotGet(std::string_view key) = 0;
  // The same read for a caller that does its own cache admission.
  virtual CoTryTask<std::optional<String>> snapshotGetNoFill(std::string_view key) { return snapshotGet(key); }

  virtual CoTryTask<std::optional<String>> get(std::string_view key) {
    // fallback to snapshotGet by default.
    co_return co_await snapshotGet(key);
  }

  struct KeyValue {
    String key;
    String value;

    KeyValue(String k, String v)
        : key(std::move(k)),
          value(std::move(v)) {}

    KeyValue(std::string_view k, std::string_view v)
        : key(k),
          value(v) {}

    std::tuple<const String &, const String &> pair() const { return {key, value}; }
  };

  struct KeySelector {
    std::string_view key;
    bool inclusive;

    KeySelector(std::string_view k, bool argInclusive)
        : key(k),
          inclusive(argInclusive) {}
  };

  struct GetRangeResult : public folly::MoveOnly {
    std::vector<KeyValue> kvs;
    bool hasMore;

    GetRangeResult(std::vector<KeyValue> argKvs, bool argHasMore)
        : kvs(std::move(argKvs)),
          hasMore(argHasMore) {}
  };
  virtual CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin,
                                                     const KeySelector &end,
                                                     int32_t limit) = 0;
  virtual CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) = 0;

  virtual CoTryTask<void> cancel() = 0;
  virtual void reset() = 0;
};

class IReadWriteTransaction : public IReadOnlyTransaction {
 public:
  IReadWriteTransaction() = default;
  IReadWriteTransaction(IReadWriteTransaction &&other) noexcept
      : mutationRejected_(other.mutationRejected_.load()),
        committed_(other.committed_.load()) {}
  ~IReadWriteTransaction() override = default;

  // The difference of `snapshotGet` and `get` is the former needs no conflict validation and hence won't cause a
  // read-write transaction fail.
  CoTryTask<std::optional<String>> get(std::string_view key) override = 0;
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override = 0;

  // Metadata is cacheable even when this process has disabled cache reads.
  // Store helpers check this before serializing; native mutation entry points
  // enforce it again. Only tracked transactions implement the production opt-in.
  // This is an enforcing check, not a capability query: failure poisons the
  // attempt so it cannot partially commit, even if the caller ignores the error.
  virtual Result<Void> checkMetadataWrite() const {
    mutationRejected_ = true;
    return makeError(StatusCode::kInvalidArg, "INOD/DENT mutations require a tracked transaction");
  }

  // After a successful commit, how the attempt labels an INOD/DENT key for
  // conditional reads: nullopt when the attempt did not write it, otherwise the
  // commit version when the committed value is known exactly, or 0. Untracked
  // transactions cannot tell and always answer 0.
  virtual std::optional<uint64_t> committedLabel(std::string_view) const { return uint64_t(0); }

  static bool isMetadataKey(std::string_view key) {
    return key.starts_with(toStr(KeyPrefix::Inode)) || key.starts_with(toStr(KeyPrefix::Dentry));
  }

  // Add a read conflict key to transaction without performing associated read.
  virtual CoTryTask<void> addReadConflict(std::string_view key) = 0;
  virtual CoTryTask<void> addReadConflictRange(std::string_view begin, std::string_view end) = 0;

  virtual CoTryTask<void> set(std::string_view key, std::string_view value) = 0;
  virtual CoTryTask<void> clear(std::string_view key) = 0;

  // Declares [begin, end) as written without mutating it: the commit then
  // conflicts with every transaction whose read set intersects the range at an
  // older version, and a transaction with only write conflict ranges still
  // commits and obtains a committed version. Every backend must implement
  // this fence contract explicitly.
  virtual CoTryTask<void> addWriteConflictRange(std::string_view begin, std::string_view end) = 0;

  // A versionstamp is a 10 byte, unique, monotonically (but not sequentially) increasing value for each committed
  // transaction. The first 8 bytes are the committed version of the database (serialized in big-endian order). The last
  // 2 bytes are monotonic in the serialization order for transactions (serialized in big-endian order).
  virtual CoTryTask<void> setVersionstampedKey(std::string_view key, uint32_t offset, std::string_view value) = 0;
  virtual CoTryTask<void> setVersionstampedValue(std::string_view key, std::string_view value, uint32_t offset) = 0;

  virtual CoTryTask<void> commit() = 0;
  virtual int64_t getCommittedVersion() = 0;
  // The committed version as a Result: an error until a commit with a nonempty
  // write set (or write conflict range) has succeeded.
  virtual Result<int64_t> getCommittedVersionResult() {
    const auto version = getCommittedVersion();
    if (version < 0) return makeError(TransactionCode::kFailed, "Transaction has no committed version");
    return version;
  }

 protected:
  // A commit that passed checkCommit() ends the attempt, whatever its outcome.
  // Until reset(), a successful onError() or cancel(), engines refuse every
  // read, write, conflict range, read-version query and commit; querying the
  // committed version or errors and setReadVersion() remain available.
  Result<Void> checkUsable() const {
    if (committed_) return makeError(StatusCode::kInvalidArg, "Committed transaction must be reset before reuse");
    return Void{};
  }
  Result<Void> checkMutation(std::string_view key) {
    RETURN_ON_ERROR(checkUsable());
    return checkedMutation(beforeMutation(key));
  }
  Result<Void> checkClearRange(std::string_view begin, std::string_view end) {
    RETURN_ON_ERROR(checkUsable());
    return checkedMutation(beforeClearRange(begin, end));
  }
  // Admits a commit and ends the attempt.
  Result<Void> checkCommit() {
    RETURN_ON_ERROR(checkUsable());
    if (mutationRejected_) {
      return makeError(StatusCode::kInvalidArg, "Transaction contains a rejected metadata mutation; reset required");
    }
    RETURN_ON_ERROR(beforeCommit());
    committed_ = true;
    return Void{};
  }
  void resetMutationGuard() {
    mutationRejected_ = false;
    committed_ = false;
    onNativeReset();
  }
  // Engines end every attempt here: reset(), a successful onError() and
  // cancel(), also when called explicitly qualified.
  virtual void onNativeReset() {}

  // Engines call these hooks even for explicitly qualified Base::set/commit.
  // Tracking at the mutation boundary prevents bypassing an override above it.
  virtual Result<Void> beforeMutation(std::string_view key) {
    if (isMetadataKey(key)) return checkMetadataWrite();
    return Void{};
  }
  virtual Result<Void> beforeCommit() const { return Void{}; }
  virtual Result<Void> beforeClearRange(std::string_view begin, std::string_view end);
  Result<Void> beforeVersionstampedKey(std::string_view key, uint32_t offset) {
    // A changed key cannot register its exact point dependency. Also reject a
    // stamp overlapping the family prefix, even when the placeholder is not
    // itself an INOD/DENT key.
    if (isMetadataKey(key) || (offset < 4 && (toStr(KeyPrefix::Inode).starts_with(key.substr(0, offset)) ||
                                              toStr(KeyPrefix::Dentry).starts_with(key.substr(0, offset))))) {
      return checkedMutation(
          makeError(StatusCode::kInvalidArg, "Versionstamped INOD/DENT keys cannot track their final key"));
    }
    return checkMutation(key);
  }

 private:
  Result<Void> checkedMutation(Result<Void> result) {
    if (!result) mutationRejected_ = true;
    return result;
  }
  // A refused protected write must not leave a partially committable attempt
  // when its caller accidentally ignores the error. Mutations may be parallel.
  mutable std::atomic<bool> mutationRejected_ = false;
  std::atomic<bool> committed_ = false;
};

struct TransactionHelper {
  static bool isTransactionError(const Status &error);

  static bool isRetryable(const Status &error, bool allowMaybeCommitted);

  static String keyAfter(std::string_view key);

  static String prefixListEndKey(std::string_view prefix);

  struct ListByPrefixOptions {
    bool snapshot = true;
    bool inclusive = true;
    size_t limit = 0;

    ListByPrefixOptions() = default;
    ListByPrefixOptions &withSnapshot(bool v) {
      snapshot = v;
      return *this;
    }
    ListByPrefixOptions &withInclusive(bool v) {
      inclusive = v;
      return *this;
    }
    ListByPrefixOptions &withLimit(size_t v) {
      limit = v;
      return *this;
    }
  };

  using KeyValue = IReadOnlyTransaction::KeyValue;
  static CoTryTask<std::vector<KeyValue>> listByPrefix(IReadOnlyTransaction &txn,
                                                       std::string_view prefix,
                                                       ListByPrefixOptions options);

  template <typename T, typename Fn>
  static CoTryTask<std::vector<T>> listByPrefix(IReadOnlyTransaction &txn,
                                                std::string_view prefix,
                                                ListByPrefixOptions options,
                                                Fn &&unpack) {
    auto listRes = co_await listByPrefix(txn, prefix, options);
    CO_RETURN_ON_ERROR(listRes);
    std::vector<T> res;
    for (auto &[k, v] : *listRes) {
      auto entry = unpack(k, v);
      CO_RETURN_ON_ERROR(entry);
      res.push_back(std::move(*entry));
    }
    co_return res;
  }
};

}  // namespace hf3fs::kv
