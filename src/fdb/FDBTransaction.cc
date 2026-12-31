#include "FDBTransaction.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <folly/Likely.h>
#include <folly/Portability.h>
#include <folly/Random.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/futures/detail/Types.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <foundationdb/fdb_c_types.h>
#include <string>
#include <string_view>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/RandomUtils.h"
#include "common/utils/Result.h"
#include "common/utils/SerDeser.h"
#include "common/utils/Status.h"
#include "common/utils/UtcTime.h"
#include "fdb/FDB.h"
#include "foundationdb/fdb_c_options.g.h"

#define CHECK_FDB_ERRCODE(op, code)                          \
  do {                                                       \
    fdb_error_t errcode = code;                              \
    if (UNLIKELY(errcode != 0)) {                            \
      errcode_ = errcode;                                    \
      if (UNLIKELY(errcode == error_code_not_committed)) {   \
        XLOGF(WARN,                                          \
              "FDBTransaction {} failed, err: {}, msg: {}.", \
              magic_enum::enum_name(op),                     \
              errcode,                                       \
              fdb::DB::errorMsg(errcode));                   \
      } else {                                               \
        XLOGF(ERR,                                           \
              "FDBTransaction {} failed, err: {}, msg: {}.", \
              magic_enum::enum_name(op),                     \
              errcode,                                       \
              fdb::DB::errorMsg(errcode));                   \
      }                                                      \
      co_return makeFDBError(errcode, op);                   \
    }                                                        \
  } while (0)

#define FAULT_INJECTION_ON_COMMIT(db_name, injectMaybeCommitted)                                             \
  do {                                                                                                       \
    if (FAULT_INJECTION()) {                                                                                 \
      auto delayMs = folly::Random::rand32(20, 100);                                                         \
      errcode_ = hf3fs::RandomUtils::randomSelect(std::vector<fdb_error_t>{error_code_not_committed,         \
                                                                           error_code_commit_unknown_result, \
                                                                           error_code_transaction_too_old,   \
                                                                           error_code_tag_throttled});       \
      XLOGF(WARN, "Inject fault on commit, errCode: {}, delayMs: {}.", errcode_.load(), delayMs);            \
      if (errcode_ == error_code_commit_unknown_result && folly::Random::oneIn(2)) {                         \
        injectMaybeCommitted = true;                                                                         \
        XLOGF(WARN, "Inject maybeCommitted on commit, commit transaction in " #db_name ".");                 \
      } else {                                                                                               \
        co_return makeError(convertError(errcode_, op), "Inject fault on commit.");                          \
      }                                                                                                      \
    }                                                                                                        \
  } while (0)

#define FAULT_INJECTION_ON_GET(op_name)                                                                 \
  do {                                                                                                  \
    if (FAULT_INJECTION()) {                                                                            \
      auto delayMs = folly::Random::rand32(20, 100);                                                    \
      errcode_ = hf3fs::RandomUtils::randomSelect(                                                      \
          std::vector<fdb_error_t>{error_code_transaction_too_old, error_code_tag_throttled});          \
      XLOGF(WARN, "Inject fault on " #op_name ", errCode: {}, delayMs: {}.", errcode_.load(), delayMs); \
      co_await folly::coro::sleep(std::chrono::milliseconds(delayMs));                                  \
      co_return makeError(convertError(errcode_, op), "Inject fault on " #op_name);                     \
    }                                                                                                   \
  } while (0)

namespace hf3fs::kv {
namespace {

enum class Op {
  Get = 0,
  SnapshotGet,
  GetRange,
  SnapshotGetRange,
  AddReadConflict,
  AddWriteConflict,
  Commit,
  Cancel,
  Set,
  SetVersionstampedKey,
  SetVersionstampedValue,
  Clear,
  ClearRange,
  GetReadVersion,
};

template <Op op>
struct OpRecorder {
  static constexpr bool recordFailed = false;
  static constexpr bool recordLatency = false;
  static monitor::CountRecorder totalRecorder;
};

#define OP_RECORDER_BASIC(op, name)                                              \
  template <>                                                                    \
  struct OpRecorder<op> {                                                        \
    static constexpr bool recordFailed = false;                                  \
    static constexpr bool recordLatency = false;                                 \
    static inline monitor::CountRecorder totalRecorder{"fdb_total_count_" name}; \
  }

#define OP_RECORDER_FAILED(op, name)                                               \
  template <>                                                                      \
  struct OpRecorder<op> {                                                          \
    static constexpr bool recordFailed = true;                                     \
    static constexpr bool recordLatency = false;                                   \
    static inline monitor::CountRecorder totalRecorder{"fdb_total_count_" name};   \
    static inline monitor::CountRecorder failedRecorder{"fdb_failed_count_" name}; \
  }

#define OP_RECORDER_LATENCY(op, name)                                              \
  template <>                                                                      \
  struct OpRecorder<op> {                                                          \
    static constexpr bool recordFailed = true;                                     \
    static constexpr bool recordLatency = true;                                    \
    static inline monitor::CountRecorder totalRecorder{"fdb_total_count_" name};   \
    static inline monitor::CountRecorder failedRecorder{"fdb_failed_count_" name}; \
    static inline monitor::LatencyRecorder latencyRecorder{"fdb_latency_" name};   \
  }

OP_RECORDER_BASIC(Op::Set, "set");
OP_RECORDER_BASIC(Op::SetVersionstampedKey, "set_versionstamped_key");
OP_RECORDER_BASIC(Op::SetVersionstampedValue, "set_versionstamped_value");
OP_RECORDER_BASIC(Op::Cancel, "cancel");
OP_RECORDER_BASIC(Op::Clear, "clear");
OP_RECORDER_BASIC(Op::ClearRange, "clear_range");
OP_RECORDER_FAILED(Op::AddReadConflict, "add_read_conflict");
OP_RECORDER_FAILED(Op::AddWriteConflict, "add_write_conflict");
OP_RECORDER_LATENCY(Op::Get, "get");
OP_RECORDER_LATENCY(Op::SnapshotGet, "snapshot_get");
OP_RECORDER_LATENCY(Op::GetRange, "get_range");
OP_RECORDER_LATENCY(Op::SnapshotGetRange, "snapshot_get_range");
OP_RECORDER_LATENCY(Op::Commit, "commit");
OP_RECORDER_LATENCY(Op::GetReadVersion, "get_read_version");

monitor::CountRecorder retryConflict("fdb.retry_conflict");
monitor::CountRecorder retryOther("fdb.retry_other");
monitor::LatencyRecorder retryBackoff("fdb.retry_backoff");

#define ERROR(name, code, desp) constexpr int error_code_##name = code;
FOLLY_PUSH_WARNING
FOLLY_GNU_DISABLE_WARNING("-Wpedantic")
#include "error_definitions.h"
FOLLY_POP_WARNING
#undef ERROR

bool isRetryableNotCommitted(fdb_error_t code) {
  return fdb_error_predicate(FDB_ERROR_PREDICATE_RETRYABLE_NOT_COMMITTED, code) != 0;
}

uint32_t convertError(fdb_error_t code, Op op) {
  // see: Transaction::onError (foundationdb/fdbclient/NativeAPI.actor.cpp:7036)
  // see: fdb_error_predicate (foundationdb/bindings/c/fdb_c.cpp:71)
  // FDB 7.1 (x86) and 7.3 (ARM64) disagree about whether 1078, 1223 and 2137 are
  // retryable. The API version and error definitions are shared between both builds,
  // so ask the linked client's predicate for these version-dependent codes.
  assert(code != 0);
  switch (code) {
    case error_code_not_committed:
      return TransactionCode::kConflict;

    case error_code_commit_unknown_result:
      return TransactionCode::kMaybeCommitted;

    case error_code_proxy_memory_limit_exceeded:
      return TransactionCode::kResourceConstrained;

    case error_code_grv_proxy_memory_limit_exceeded:
      return isRetryableNotCommitted(code) ? TransactionCode::kResourceConstrained : TransactionCode::kFailed;

    case error_code_process_behind:
      return TransactionCode::kProcessBehind;

    case error_code_batch_transaction_throttled:
    case error_code_tag_throttled:
      return TransactionCode::kThrottled;

    case error_code_proxy_tag_throttled:
      return isRetryableNotCommitted(code) ? TransactionCode::kThrottled : TransactionCode::kFailed;

    case error_code_transaction_too_old:
      return TransactionCode::kTooOld;

    case error_code_future_version:
      return TransactionCode::kFutureVersion;

    case error_code_connection_failed:
    case error_code_blocked_from_network_thread:
      return TransactionCode::kNetworkError;

    case error_code_transaction_cancelled:
      return TransactionCode::kCanceled;

    case error_code_database_locked:
      return TransactionCode::kRetryable;

    case error_code_unknown_tenant:
      return isRetryableNotCommitted(code) ? TransactionCode::kRetryable : TransactionCode::kFailed;

    case error_code_cluster_version_changed:
      return op == Op::Commit ? TransactionCode::kMaybeCommitted : TransactionCode::kRetryable;

    // The mutations themselves are invalid; doing the same work again in a new transaction
    // cannot succeed, so these must not be retried.
    case error_code_transaction_too_large:
    case error_code_key_too_large:
    case error_code_value_too_large:
      return TransactionCode::kTooLarge;
  }
  return TransactionCode::kFailed;
}

inline folly::Unexpected<Status> makeFDBError(fdb_error_t code, Op op) {
  auto msg = fmt::format("FDB error: {}, msg: {}", code, fdb::DB::errorMsg(code));
  return makeError(convertError(code, op), std::move(msg));
}

std::string appendOffset(std::string_view str, uint32_t offset) {
  String buf;
  buf.reserve(str.size() + sizeof(offset));
  Serializer ser{buf};
  ser.putRaw(str.data(), str.size());
  ser.put(folly::Endian::little32(offset));
  assert(buf.size() == str.size() + 4);
  return buf;
}

}  // namespace

CommitOutcome classifyCommitOutcome(const Result<Void> &result, bool commitStarted) {
  if (!commitStarted) return CommitOutcome::NoEffect;
  if (result) return CommitOutcome::Committed;
  switch (result.error().code()) {
    case TransactionCode::kConflict:
    case TransactionCode::kTooOld:
    case TransactionCode::kThrottled:
    case TransactionCode::kResourceConstrained:
    case TransactionCode::kProcessBehind:
    case TransactionCode::kFutureVersion:
    // Rejected before anything was applied.
    case TransactionCode::kTooLarge:
      return CommitOutcome::NoEffect;
    default:
      return CommitOutcome::Unknown;
  }
}

// Runs one operation against the native transaction, creating it first when
// this is the transaction's first use. A creation failure is the operation's
// failure: it is recorded in errcode_ and returned like any other FDB error.
template <auto op>
struct detail::OpWrapper {
  using Clock = std::chrono::steady_clock;

  template <typename F>
  static std::invoke_result_t<F, Op> run(FDBTransaction &txn, F &&f) {
    using R = typename std::invoke_result_t<F, Op>::StorageType;
    // commit() admits itself through checkCommit(); cancel() stays available.
    if constexpr (op != Op::Commit && op != Op::Cancel) {
      if (auto usable = txn.checkUsable(); UNLIKELY(usable.hasError())) {
        co_return makeError(std::move(usable.error()));
      }
    }
    OpRecorder<op>::totalRecorder.addSample(1);
    auto start = Clock::now();
    std::optional<R> result;
    if (const auto errcode = txn.prepare(); UNLIKELY(errcode != 0)) {
      txn.errcode_ = errcode;
      XLOGF(ERR,
            "FDBTransaction {} failed, err: {}, msg: {}.",
            magic_enum::enum_name(op),
            errcode,
            fdb::DB::errorMsg(errcode));
      result.emplace(makeFDBError(errcode, op));
    } else {
      result.emplace(co_await f(op));
    }
    auto duration = Clock::now() - start;
    if (UNLIKELY(result->hasError())) {
      if constexpr (OpRecorder<op>::recordFailed) {
        auto tagset =
            monitor::TagSet::create(monitor::TagKey::kStatusCode, String(StatusCode::toString(result->error().code())));
        OpRecorder<op>::failedRecorder.addSample(1, tagset);
      }
    }
    if constexpr (OpRecorder<op>::recordLatency) {
      OpRecorder<op>::latencyRecorder.addSample(duration);
    }
    co_return std::move(*result);
  }
};

FDBTransaction::FDBTransaction(FDBTransaction &&other) noexcept
    : IReadWriteTransaction(std::move(other)),
      db_(std::move(other.db_)),
      maxRetryDelayMs_(other.maxRetryDelayMs_.load()),
      creationError_(other.creationError_),
      prefetchReadVersion_(other.prefetchReadVersion_),
      errcode_(other.errcode_.load()),
      commitSucceeded_(other.commitSucceeded_) {
  if (other.tr_.has_value()) tr_.try_emplace(std::move(*other.tr_));
}

namespace {
fdb_error_t applyMaxRetryDelay(fdb::Transaction &tr, int64_t ms) {
  return tr.setOption(FDB_TR_OPTION_MAX_RETRY_DELAY, std::string_view(reinterpret_cast<const char *>(&ms), sizeof(ms)));
}
}  // namespace

fdb_error_t FDBTransaction::prepare() {
  tr_.try_emplace_with([&] {
    fdb::Transaction tr(*db_);
    creationError_ = tr.error();
    tr.setPrefetchReadVersionOnRead(prefetchReadVersion_);
    if (const auto ms = maxRetryDelayMs_.load(); !creationError_ && ms >= 0) {
      creationError_ = applyMaxRetryDelay(tr, ms);
    }
    XLOGF_IF(ERR, creationError_, "FDBTransaction creation failed, errcode {}", creationError_);
    return tr;
  });
  return creationError_;
}

Result<Void> FDBTransaction::setMaxRetryDelay(Duration delay) {
  const int64_t ms = delay.asMs().count();
  maxRetryDelayMs_.store(ms);
  if (!tr_.has_value()) return Void{};  // applied by prepare()
  auto error = creationError_ ? creationError_ : applyMaxRetryDelay(*tr_, ms);
  if (error) {
    XLOGF(ERR, "FDBTransaction failed to set max retry delay, errcode {}", error);
    return makeError(StatusCode::kInvalidArg, fdb::DB::errorMsg(error));
  }
  return Void{};
}

void FDBTransaction::prefetchReadVersionOnRead() {
  prefetchReadVersion_ = true;
  if (tr_.has_value()) tr_->setPrefetchReadVersionOnRead(true);  // otherwise applied by prepare()
}

CoTryTask<std::optional<String>> FDBTransaction::get(std::string_view key) {
  co_return co_await detail::OpWrapper<Op::Get>::run(*this, [&](Op op) -> CoTryTask<std::optional<String>> {
    FAULT_INJECTION_ON_GET(get);

    auto result = co_await tr_->get(key);
    CHECK_FDB_ERRCODE(op, result.error());
    co_return std::move(result.value());
  });
}

CoTryTask<FDBTransaction::GetRangeResult> FDBTransaction::getRange(const KeySelector &begin,
                                                                   const KeySelector &end,
                                                                   int32_t limit) {
  co_return co_await detail::OpWrapper<Op::GetRange>::run(*this, [&](Op op) -> CoTryTask<GetRangeResult> {
    FAULT_INJECTION_ON_GET(getRange);

    fdb::KeySelector innerBegin(begin.key, !begin.inclusive, 1);
    fdb::KeySelector innerEnd(end.key, end.inclusive, 1);
    fdb::GetRangeLimits limits(limit);
    auto result = co_await tr_->getRange(innerBegin, innerEnd, limits, /* iteration */ 0, /* snapshot */ false);
    CHECK_FDB_ERRCODE(op, result.error());
    co_return GetRangeResult(std::move(result.value().first), result.value().second);
  });
}

CoTryTask<FDBTransaction::GetRangeResult> FDBTransaction::snapshotGetRange(const KeySelector &begin,
                                                                           const KeySelector &end,
                                                                           int32_t limit) {
  co_return co_await detail::OpWrapper<Op::SnapshotGetRange>::run(*this, [&](Op op) -> CoTryTask<GetRangeResult> {
    FAULT_INJECTION_ON_GET(snapshotGetRange);

    fdb::KeySelector innerBegin(begin.key, !begin.inclusive, 1);
    fdb::KeySelector innerEnd(end.key, end.inclusive, 1);
    fdb::GetRangeLimits limits(limit);
    auto result = co_await tr_->getRange(innerBegin, innerEnd, limits, /* iteration */ 0, /* snapshot */ true);
    CHECK_FDB_ERRCODE(op, result.error());
    co_return GetRangeResult(std::move(result.value().first), result.value().second);
  });
}

CoTryTask<void> FDBTransaction::cancel() {
  co_return co_await detail::OpWrapper<Op::Cancel>::run(*this, [&](Op op) -> CoTryTask<void> {
    tr_->cancel();
    resetMutationGuard();
    co_return Void{};
  });
}

CoTryTask<std::optional<String>> FDBTransaction::snapshotGet(std::string_view key) {
  co_return co_await detail::OpWrapper<Op::SnapshotGet>::run(*this, [&](Op op) -> CoTryTask<std::optional<String>> {
    FAULT_INJECTION_ON_GET(snapshotGet);

    auto result = co_await tr_->get(key, /* snapshot = */ true);
    CHECK_FDB_ERRCODE(op, result.error());
    co_return std::move(result.value());
  });
}

CoTryTask<void> FDBTransaction::addReadConflict(std::string_view key) {
  co_return co_await detail::OpWrapper<Op::AddReadConflict>::run(*this, [&](Op op) -> CoTryTask<void> {
    String endKey = TransactionHelper::keyAfter(key);
    fdb::KeyRangeView range;
    range.beginKey = key;
    range.endKey = endKey;
    auto result = tr_->addConflictRange(range, FDBConflictRangeType::FDB_CONFLICT_RANGE_TYPE_READ);
    CHECK_FDB_ERRCODE(op, result);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::addReadConflictRange(std::string_view begin, std::string_view end) {
  co_return co_await detail::OpWrapper<Op::AddReadConflict>::run(*this, [&](Op op) -> CoTryTask<void> {
    fdb::KeyRangeView range;
    range.beginKey = begin;
    range.endKey = end;
    auto result = tr_->addConflictRange(range, FDBConflictRangeType::FDB_CONFLICT_RANGE_TYPE_READ);
    CHECK_FDB_ERRCODE(op, result);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::addWriteConflictRange(std::string_view begin, std::string_view end) {
  if (begin >= end) {
    co_return makeError(StatusCode::kInvalidArg, "Write conflict range must be nonempty and ordered");
  }
  co_return co_await detail::OpWrapper<Op::AddWriteConflict>::run(*this, [&](Op op) -> CoTryTask<void> {
    fdb::KeyRangeView range{begin, end};
    auto result = tr_->addConflictRange(range, FDBConflictRangeType::FDB_CONFLICT_RANGE_TYPE_WRITE);
    CHECK_FDB_ERRCODE(op, result);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::set(std::string_view key, std::string_view value) {
  CO_RETURN_ON_ERROR(checkMutation(key));
  co_return co_await detail::OpWrapper<Op::Set>::run(*this, [&](Op op) -> CoTryTask<void> {
    tr_->set(key, value);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::setVersionstampedKey(std::string_view key, uint32_t offset, std::string_view value) {
  CO_RETURN_ON_ERROR(beforeVersionstampedKey(key, offset));
  if (offset > key.size() || key.size() - offset < 10) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("setVersionstampedKey: {} + 10 > key.size {}", offset, key.size()));
  }
  co_return co_await detail::OpWrapper<Op::SetVersionstampedKey>::run(*this, [&](Op op) -> CoTryTask<void> {
    tr_->atomicOp(appendOffset(key, offset), value, FDB_MUTATION_TYPE_SET_VERSIONSTAMPED_KEY);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::setVersionstampedValue(std::string_view key, std::string_view value, uint32_t offset) {
  CO_RETURN_ON_ERROR(checkMutation(key));
  if (offset > value.size() || value.size() - offset < 10) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("setVersionstampedValue: {} + 10 > value.size {}", offset, value.size()));
  }
  co_return co_await detail::OpWrapper<Op::SetVersionstampedValue>::run(*this, [&](Op op) -> CoTryTask<void> {
    tr_->atomicOp(key, appendOffset(value, offset), FDB_MUTATION_TYPE_SET_VERSIONSTAMPED_VALUE);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::clear(std::string_view key) {
  CO_RETURN_ON_ERROR(checkMutation(key));
  co_return co_await detail::OpWrapper<Op::Clear>::run(*this, [&](Op op) -> CoTryTask<void> {
    tr_->clear(key);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::clearRange(std::string_view begin, std::string_view end) {
  CO_RETURN_ON_ERROR(checkClearRange(begin, end));
  co_return co_await detail::OpWrapper<Op::ClearRange>::run(*this, [&](Op op) -> CoTryTask<void> {
    fdb::KeyRangeView range;
    range.beginKey = begin;
    range.endKey = end;
    tr_->clearRange(range);
    co_return Void{};
  });
}

CoTryTask<void> FDBTransaction::commit() {
  CO_RETURN_ON_ERROR(checkCommit());
  commitSucceeded_ = false;
  errcode_ = 0;
  co_return co_await detail::OpWrapper<Op::Commit>::run(*this, [&](Op op) -> CoTryTask<void> {
    bool injectMaybeCommitted = false;
    FAULT_INJECTION_ON_COMMIT(FoundationDB, injectMaybeCommitted);

    auto result = co_await tr_->commit();
    if (UNLIKELY(injectMaybeCommitted)) {
      errcode_ = error_code_commit_unknown_result;
      XLOGF(WARN, "Inject maybeCommitted error after commit, FoundationDB commit result is {}.", result.error());
      co_return makeError(convertError(errcode_, op), "Fault injection commit unknown result.");
    }
    CHECK_FDB_ERRCODE(op, result.error());
    commitSucceeded_ = true;
    co_return Void{};
  });
}

void FDBTransaction::reset() {
  resetMutationGuard();
  commitSucceeded_ = false;
  errcode_ = 0;
  // A transaction that never reached FDB has nothing to reset.
  if (!tr_.has_value() || creationError_) return;
  tr_->reset();
  // fdb_transaction_reset() restores the database defaults; keep the one
  // per-transaction tunable so a retry still honours its backoff cap.
  if (const auto ms = maxRetryDelayMs_.load(); ms >= 0) {
    if (auto error = applyMaxRetryDelay(*tr_, ms)) {
      XLOGF(ERR, "FDBTransaction failed to restore max retry delay, errcode {}", error);
      errcode_ = error;
    }
  }
}

CoTask<bool> FDBTransaction::onError(fdb_error_t errcode) {
  commitSucceeded_ = false;
  if (errcode == error_code_not_committed) {
    retryConflict.addSample(1);
  } else {
    retryOther.addSample(1);
  }
  if (auto error = prepare()) {
    errcode_ = error;
    co_return false;
  }
  auto begin = SteadyClock::now();
  auto ret = co_await tr_->onError(errcode);
  retryBackoff.addSample(SteadyClock::now() - begin);
  errcode_ = ret.error();
  if (ret.error() == 0) resetMutationGuard();
  co_return ret.error() == 0;
}

Status FDBTransaction::testFDBError(fdb_error_t errCode, bool commit) {
  return makeFDBError(errCode, commit ? Op::Commit : Op::Get).error();
}

CoTryTask<int64_t> FDBTransaction::getReadVersion() {
  co_return co_await detail::OpWrapper<Op::GetReadVersion>::run(*this, [&](Op op) -> CoTryTask<int64_t> {
    auto r = co_await tr_->getReadVersion();
    CHECK_FDB_ERRCODE(Op::GetReadVersion, r.error());
    co_return r.value();
  });
}

void FDBTransaction::setReadVersion(int64_t version) {
  if (version >= 0) {
    if (auto error = prepare()) {
      errcode_ = error;
      return;
    }
    tr_->setReadVersion(version);
  }
}

int64_t FDBTransaction::getCommittedVersion() {
  auto result = getCommittedVersionResult();
  return result ? *result : -1;
}

Result<int64_t> FDBTransaction::getCommittedVersionResult() {
  if (!commitSucceeded_) {
    return makeError(TransactionCode::kFailed, "Committed version requires a successful commit");
  }
  int64_t version = -1;
  auto errcode = tr_->getCommittedVersion(&version);
  if (errcode != 0) {
    return makeFDBError(errcode, Op::Commit);
  }
  if (version < 0) {
    return makeError(TransactionCode::kFailed, "Transaction has no committed version");
  }
  return version;
}

}  // namespace hf3fs::kv
