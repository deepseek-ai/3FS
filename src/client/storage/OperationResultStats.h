#pragma once

#include <cstddef>
#include <cstdint>
#include <folly/logging/xlog.h>

#include "common/utils/StatusCode.h"

namespace hf3fs::storage::client {

// Batch statistics and pure result classification only. Callers own log levels,
// emission conditions and detail limits; this helper does not emit any logs.
class OperationResultStats {
 public:
  enum class Collector { kStorage, kBlob };
  // Diagnostic categories, not success/failure: kExpected also includes non-OK results.
  enum class ResultKind { kExpected, kConflict, kError };

  explicit OperationResultStats(Collector collector)
      : collector_(collector) {}

  // Classify once and update counts independently of enabled log levels.
  // The returned kind describes this result, not the batch or the log level.
  ResultKind classifyAndRecord(status_code_t code) {
    const auto kind = classify(code);
    if (code != StatusCode::kOK) ++numNonOkResults_;
    if (code == StorageClientCode::kChunkNotFound) ++numNotFoundResults_;
    switch (kind) {
      case ResultKind::kExpected:
        break;
      case ResultKind::kConflict:
        ++numConflictResults_;
        break;
      case ResultKind::kError:
        ++numErrorResults_;
        break;
    }
    return kind;
  }

  // Raw status counts. Non-OK includes expected misses, conflicts and errors.
  size_t numNonOkResults() const { return numNonOkResults_; }
  size_t numNotFoundResults() const { return numNotFoundResults_; }

  // Classification counts. These are subsets of numNonOkResults(), not additional failures.
  size_t numConflictResults() const { return numConflictResults_; }
  size_t numErrorResults() const { return numErrorResults_; }

 private:
  ResultKind classify(status_code_t code) const {
    switch (code) {
      case StatusCode::kOK:
      case StorageClientCode::kChunkNotFound:
        return ResultKind::kExpected;
      case StorageClientCode::kBlobAlreadyExists:
      case StorageClientCode::kChunkAccessTimestampMismatch:
        return collector_ == Collector::kStorage ? ResultKind::kExpected : ResultKind::kError;
      case StorageClientCode::kWriteConflict:
      case StorageClientCode::kChunkAlreadyExists:
      case StorageClientCode::kChunkETagMismatch:
        return ResultKind::kConflict;
      default:
        return ResultKind::kError;
    }
  }

  Collector collector_;
  size_t numNonOkResults_ = 0;     // status != OK, regardless of diagnostic category.
  size_t numNotFoundResults_ = 0;  // status == StorageClientCode::kChunkNotFound.
  size_t numConflictResults_ = 0;  // classify(status) == ResultKind::kConflict.
  size_t numErrorResults_ = 0;     // classify(status) == ResultKind::kError.
};

// Only these levels may be passed to STORAGE_LOGF. Values match Folly so callers
// can include the selected level in an existing folly::LogLevel summary.
enum class OperationLogLevel : uint32_t {
  kDebug5 = static_cast<uint32_t>(folly::LogLevel::DBG5),
  kInfo = static_cast<uint32_t>(folly::LogLevel::INFO),
  kWarning = static_cast<uint32_t>(folly::LogLevel::WARN),
  kError = static_cast<uint32_t>(folly::LogLevel::ERR),
};

// Per batch, independently for Error and Conflict results.
inline constexpr size_t kMaxDetailLogsPerKind = 1000;

// Pure selection, after classifyAndRecord(): the current result is already counted.
// Both collectors use DBG5 for expected results and details beyond the per-kind
// limit. Counts do not depend on enabled log levels; this is not a count of
// emitted messages or a time rate limit.
inline OperationLogLevel selectDetailLogLevel(OperationResultStats::ResultKind kind,
                                              const OperationResultStats &stats) {
  auto level = OperationLogLevel::kDebug5;
  size_t count = 0;
  switch (kind) {
    case OperationResultStats::ResultKind::kExpected:
      break;
    case OperationResultStats::ResultKind::kConflict:
      level = OperationLogLevel::kWarning;
      count = stats.numConflictResults();
      break;
    case OperationResultStats::ResultKind::kError:
      level = OperationLogLevel::kError;
      count = stats.numErrorResults();
      break;
  }
  return count <= kMaxDetailLogsPerKind ? level : OperationLogLevel::kDebug5;
}

}  // namespace hf3fs::storage::client

// XLOG_IS_ON uses the file where it expands to select the log category, so this
// must be a macro to check the category of the calling log site.
#define STORAGE_DETAIL_LOG_ENABLED(level)                                \
  ([&] {                                                                 \
    using StorageLogLevel = ::hf3fs::storage::client::OperationLogLevel; \
    switch (level) {                                                     \
      case StorageLogLevel::kDebug5:                                     \
        return XLOG_IS_ON(DBG5);                                         \
      case StorageLogLevel::kInfo:                                       \
        return XLOG_IS_ON(INFO);                                         \
      case StorageLogLevel::kWarning:                                    \
        return XLOG_IS_ON(WARN);                                         \
      case StorageLogLevel::kError:                                      \
        return XLOG_IS_ON(ERR);                                          \
    }                                                                    \
    return false;                                                        \
  }())

#define STORAGE_LOG(level, message)                                      \
  do {                                                                   \
    using StorageLogLevel = ::hf3fs::storage::client::OperationLogLevel; \
    const StorageLogLevel storageLogLevel = (level);                     \
    switch (storageLogLevel) {                                           \
      case StorageLogLevel::kDebug5:                                     \
        XLOG(DBG5, message);                                             \
        break;                                                           \
      case StorageLogLevel::kInfo:                                       \
        XLOG(INFO, message);                                             \
        break;                                                           \
      case StorageLogLevel::kWarning:                                    \
        XLOG(WARN, message);                                             \
        break;                                                           \
      case StorageLogLevel::kError:                                      \
        XLOG(ERR, message);                                              \
        break;                                                           \
    }                                                                    \
  } while (false)

#define STORAGE_LOGF(level, ...)                                         \
  do {                                                                   \
    using StorageLogLevel = ::hf3fs::storage::client::OperationLogLevel; \
    const StorageLogLevel storageLogLevel = (level);                     \
    switch (storageLogLevel) {                                           \
      case StorageLogLevel::kDebug5:                                     \
        XLOGF(DBG5, __VA_ARGS__);                                        \
        break;                                                           \
      case StorageLogLevel::kInfo:                                       \
        XLOGF(INFO, __VA_ARGS__);                                        \
        break;                                                           \
      case StorageLogLevel::kWarning:                                    \
        XLOGF(WARN, __VA_ARGS__);                                        \
        break;                                                           \
      case StorageLogLevel::kError:                                      \
        XLOGF(ERR, __VA_ARGS__);                                         \
        break;                                                           \
    }                                                                    \
  } while (false)
