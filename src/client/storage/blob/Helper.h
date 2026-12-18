#pragma once

#include <algorithm>
#include <boost/core/ignore_unused.hpp>
#include <cstdint>
#include <fmt/core.h>
#include <fmt/format.h>
#include <folly/Demangle.h>
#include <folly/Overload.h>
#include <folly/container/Enumerate.h>
#include <folly/container/F14Map.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/xlog.h>
#include <iterator>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "client/storage/ClientRequestContext.h"
#include "client/storage/OperationResultStats.h"
#include "client/storage/StorageMessenger.h"
#include "client/storage/blob/Blob.h"
#include "common/logging/LogHelper.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/RequestInfo.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "common/utils/StatusCodeConversion.h"
#include "common/utils/StringUtils.h"
#include "common/utils/TypeTraits.h"
#include "fbs/mgmtd/NodeInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

namespace internal {
Status getStatusImpl(const auto *op) { return op->status(); }

void setErrorCodeImpl(auto *op, auto errorCode) {
  if constexpr (std::is_same_v<decltype(errorCode), status_code_t>) {
    XLOGF_IF(FATAL, errorCode == StatusCode::kOK, "errorCode is OK");
  } else if constexpr (std::is_same_v<decltype(errorCode), Status>) {
    XLOGF_IF(FATAL, errorCode, "errorCode is OK");
  } else {
    unexpected_type(errorCode);
  }

  if constexpr (requires { op->setErrorCode(errorCode); }) {
    op->setErrorCode(errorCode);
  } else if constexpr (requires { op->result; }) {
    if constexpr (is_specialization_of_v<decltype(op->result), folly::Expected>) {
      op->result = makeError(errorCode);
    } else {
      op->result = decltype(op->result)(errorCode);
    }
  } else {
    unexpected_type(op);
  }
}

void setResultImpl(auto *op, auto result) { op->result = decltype(op->result){std::move(result)}; }

std::string getOpDesc(auto *op) {
  fmt::memory_buffer buf;
  fmt::format_to(std::back_inserter(buf), "{} operation {}", folly::demangle(typeid(*op)), fmt::ptr(op));
  if constexpr (requires { op->requestId; }) {
    fmt::format_to(std::back_inserter(buf), " with id {}", op->requestId);
  }
  if constexpr (requires { op->routingTarget; }) {
    fmt::format_to(std::back_inserter(buf), ", routing target: {}", op->routingTarget);
  }
  if constexpr (requires { op->chainId; }) {
    fmt::format_to(std::back_inserter(buf), ", chain: {}", op->chainId);
  }
  if constexpr (requires { op->chunkRange(); }) {
    fmt::format_to(std::back_inserter(buf), ", chunk range: {}", op->chunkRange());
  }
  if constexpr (requires { op->payloads; }) {
    std::string_view prefix;
    fmt::format_to(std::back_inserter(buf), ", chunks [");
    for (auto payload : op->payloads) {
      buf.append(prefix);
      if constexpr (requires { payload.updateType; }) {
        fmt::format_to(std::back_inserter(buf),
                       "{} {}",
                       magic_enum::enum_name(payload.updateType),
                       payload.key.chunkId);
      } else {
        fmt::format_to(std::back_inserter(buf), "{}", payload.key.chunkId);
      }
      prefix = ", ";
    }
    fmt::format_to(std::back_inserter(buf), "]");
  }
  return fmt::to_string(buf);
}

size_t numChannelsToAllocate(auto *op) {
  if constexpr (requires { op->chunkRange(); }) {
    return op->chunkRange().maxNumChunkIdsToProcess;
  }
  return 1;
}

}  // namespace internal

template <typename V>
inline V unwrap(std::optional<V> v) {
  XLOGF_IF(FATAL, !v, "expected value, get std::nullopt");
  return std::move(*v);
}

template <typename V>
inline V unwrap(Result<V> v) {
  XLOGF_IF(FATAL, !v, "expected value, get error {}", v.error());
  return std::move(*v);
}

#define setResultOfOp(op, res)                                              \
  do {                                                                      \
    internal::setResultImpl(op, res);                                       \
    auto status = internal::getStatusImpl(op);                              \
    XLOGF_IF(ERR,                                                           \
             !status && status.code() != StorageClientCode::kChunkNotFound, \
             "{}, status: {}",                                              \
             internal::getOpDesc(op),                                       \
             status);                                                       \
  } while (0)

#define setErrorCodeOfOp(op, error)                                \
  do {                                                             \
    internal::setErrorCodeImpl(op, error);                         \
    auto status = internal::getStatusImpl(op);                     \
    XLOGF(ERR, "{}, status: {}", internal::getOpDesc(op), status); \
  } while (0)

#define setErrorCodeOfOps(ops, error) \
  do {                                \
    for (auto op : ops) {             \
      setErrorCodeOfOp(op, (error));  \
    }                                 \
  } while (false)

// Summarize the highest selected detail level, except expected misses are INFO
// in aggregate. An all-OK batch has no summary.
#define collectFailedOps(ops, failedOps, methodType, userInfo)                                               \
  do {                                                                                                       \
    using LogLevel = ::hf3fs::storage::client::OperationLogLevel;                                            \
    auto maxLogLevel = LogLevel::kDebug5;                                                                    \
    folly::F14FastMap<LogLevel, std::string> detailLogs;                                                     \
    ::hf3fs::storage::client::OperationResultStats resultStats(                                              \
        ::hf3fs::storage::client::OperationResultStats::Collector::kBlob);                                   \
    for (auto [idx, op] : folly::enumerate(ops)) {                                                           \
      const auto code = op->statusCode();                                                                    \
      const auto resultKind = resultStats.classifyAndRecord(code);                                           \
      const auto logLevel = ::hf3fs::storage::client::selectDetailLogLevel(resultKind, resultStats);         \
      if (STORAGE_DETAIL_LOG_ENABLED(logLevel)) {                                                            \
        auto &details = detailLogs[logLevel];                                                                \
        if (!details.empty()) {                                                                              \
          details.push_back('\n');                                                                           \
        }                                                                                                    \
        fmt::format_to(std::back_inserter(details),                                                          \
                       "#{}/{} {} {} status: {}",                                                            \
                       idx + 1,                                                                              \
                       ops.size(),                                                                           \
                       code == StatusCode::kOK ? "Done" : "Failed",                                          \
                       internal::getOpDesc(op),                                                              \
                       op->status());                                                                        \
      }                                                                                                      \
      if (logLevel > maxLogLevel) {                                                                          \
        maxLogLevel = logLevel;                                                                              \
      }                                                                                                      \
      if (code != StatusCode::kOK) {                                                                         \
        (failedOps).push_back(op);                                                                           \
      }                                                                                                      \
    }                                                                                                        \
    for (const auto &[level, details] : detailLogs) {                                                        \
      STORAGE_LOG(level, details);                                                                           \
    }                                                                                                        \
    if (resultStats.numNonOkResults() != 0) {                                                                \
      const auto summaryLevel =                                                                              \
          resultStats.numNonOkResults() == resultStats.numNotFoundResults() ? LogLevel::kInfo : maxLogLevel; \
      STORAGE_LOGF(summaryLevel,                                                                             \
                   "Finally collected {}/{} failed {} operations {} issued by user {}/{}, not found: {}",    \
                   resultStats.numNonOkResults(),                                                            \
                   ops.size(),                                                                               \
                   magic_enum::enum_name(methodType),                                                        \
                   fmt::ptr(&ops),                                                                           \
                   userInfo.uid,                                                                             \
                   userInfo.gid,                                                                             \
                   resultStats.numNotFoundResults());                                                        \
    }                                                                                                        \
  } while (false)

#define reportNumFailedOps(failedOps, methodType, requestCtx)                           \
  do {                                                                                  \
    for (auto op : (failedOps)) {                                                       \
      XLOGF_IF(DFATAL,                                                                  \
               op->routingTarget.channel.id != ChannelId{0},                            \
               "Found {} assigned to failed {} operation {} not released, user: {}/{}", \
               op->routingTarget.channel,                                               \
               magic_enum::enum_name(methodType),                                       \
               fmt::ptr(op),                                                            \
               userInfo.uid,                                                            \
               userInfo.gid);                                                           \
    }                                                                                   \
  } while (false)

template <typename Op, typename T>
inline Op *getPtrOfOp(T &op) {
  if constexpr (std::is_same_v<T, std::optional<Op>>) {
    return op ? getPtrOfOp<Op>(op.value()) : nullptr;
  } else if constexpr (std::is_same_v<T, Result<Op>>) {
    return op ? getPtrOfOp<Op>(op.value()) : nullptr;
  } else if constexpr (std::is_same_v<T, Op>) {
    return &op;
  } else if constexpr (requires { static_cast<Op *>(&op); }) {
    return static_cast<Op *>(&op);
  } else {
    unexpected_type(op);
  }
}

template <typename Op>
inline std::vector<Op *> createVectorOfPtrsFromOps(std::span<Op> &ops) {
  std::vector<Op *> ptrs;
  ptrs.reserve(ops.size());
  for (auto &op : ops) ptrs.push_back(&op);
  return ptrs;
}

template <typename Op, typename T>
inline std::vector<Op *> createVectorOfPtrsFromOps(std::vector<T> &ops) {
  std::vector<Op *> ptrs;
  ptrs.reserve(ops.size());
  for (auto &op : ops) {
    auto ptr = getPtrOfOp<Op>(op);
    if (ptr) ptrs.push_back(ptr);
  }
  return ptrs;
}

template <typename Op>
inline std::vector<Op *> &createVectorOfPtrsFromOps(std::vector<Op *> &ops) {
  return ops;
}

template <typename Op, typename K>
inline std::vector<Op *> createVectorOfPtrsFromOps(std::map<K, Op> &ops) {
  std::vector<Op *> ptrs;
  ptrs.reserve(ops.size());
  for (auto &[_, v] : ops) {
    auto ptr = getPtrOfOp<Op>(v);
    if (ptr) ptrs.push_back(ptr);
  }
  return ptrs;
}

template <typename Op, typename T1, typename T2>
inline std::vector<Op *> createVectorOfPtrsFromOps(std::vector<std::pair<T1, T2>> &ops) {
  std::vector<Op *> ptrs;
  ptrs.reserve(ops.size());
  for (auto &[_, v] : ops) {
    auto ptr = getPtrOfOp<Op>(v);
    if (ptr) ptrs.push_back(ptr);
  }
  return ptrs;
}

template <typename Op, typename T>
inline std::vector<Op *> createVectorOfPtrsFromOps(T &op) {
  return {getPtrOfOp<Op>(op)};
}

template <typename IO>
inline std::vector<IO *> noop(const std::vector<IO *> &ios) {
  return ios;
}

template <typename IO>
inline std::vector<IO *> validateDataRange(const std::vector<IO *> &ios) {
  std::vector<IO *> sortedIOs(begin(ios), end(ios));

  std::sort(begin(sortedIOs), end(sortedIOs), [](const IO *a, const IO *b) { return a->data < b->data; });

  std::vector<IO *> validIOs;
  validIOs.reserve(ios.size());

  IO *lastIO = nullptr;

  for (size_t ioIndex = 0; ioIndex < sortedIOs.size(); ioIndex++) {
    auto io = sortedIOs[ioIndex];

    // A metadata-only read has no data interval. It neither needs a destination
    // nor participates in overlap checks, including when mixed with payload reads.
    constexpr bool kAllowInline = std::is_same_v<IO, ReadIO>;
    if constexpr (kAllowInline) {
      if (io->length == 0) {
        validIOs.push_back(io);
        continue;
      }
    }
    // Nonempty reads may omit the IOBuffer (inline read copies into `data`);
    // every other op type still requires both buffer and destination.
    if (io->data == nullptr || (io->buffer == nullptr && !kAllowInline)) {
      XLOGF(ERR,
            "#{}/{} IO buffer {} or user data {} is null",
            ioIndex + 1,
            ios.size(),
            fmt::ptr(io->buffer),
            fmt::ptr(io->data));
      setErrorCodeOfOps(sortedIOs, StorageClientCode::kInvalidArg);
      return {};
    }

    if (io->buffer != nullptr && !io->buffer->contains(io->data, io->length)) {
      XLOGF(ERR,
            "#{}/{} User data does not fall in the range of IO buffer {} (address {}, size {}): data address {}, "
            "length {}",
            ioIndex + 1,
            ios.size(),
            fmt::ptr(io->buffer),
            fmt::ptr(io->buffer->data()),
            io->buffer->size(),
            fmt::ptr(io->data),
            io->length);
      setErrorCodeOfOps(sortedIOs, StorageClientCode::kInvalidArg);
      return {};
    }

    if (lastIO != nullptr && io->data < lastIO->dataEnd()) {
      XLOGF(ERR,
            "#{}/{} User data overlaps: current data starts at {}, length {}; "
            "last data starts at {}, ends at {}, length {}",
            ioIndex + 1,
            ios.size(),
            fmt::ptr(io->data),
            io->length,
            fmt::ptr(lastIO->data),
            fmt::ptr(lastIO->dataEnd()),
            lastIO->length);
      setErrorCodeOfOps(sortedIOs, StorageClientCode::kInvalidArg);
      return {};
    }

    validIOs.push_back(io);
    lastIO = io;
  }

  return validIOs;
}

template <typename Op>
std::vector<Op *> validateChunkIdRange(const std::vector<Op *> &ops) {
  std::vector<Op *> validOps;
  validOps.reserve(ops.size());

  for (size_t opIndex = 0; opIndex < ops.size(); opIndex++) {
    auto op = ops[opIndex];
    if constexpr (requires { op->timestampRange; }) {
      if (op->timestampRange) {
        validOps.push_back(op);
        continue;
      }
    }
    if (op->range.begin > op->range.end || op->range.maxNumChunkIdsToProcess == 0) {
      XLOGF(ERR,
            "#{}/{} Invalid chunk id range: begin {} > end {} or maxNumChunkIdsToProcess == 0",
            opIndex + 1,
            ops.size(),
            op->range.begin,
            op->range.end,
            op->range.maxNumChunkIdsToProcess);
      setErrorCodeOfOp(op, StorageClientCode::kInvalidArg);
      continue;
    }
    if (!inBlobIdRange(op->range)) {
      XLOGF(ERR,
            "#{}/{} Invalid chunk id range: begin {} end {} not in blob id range",
            opIndex + 1,
            ops.size(),
            op->range.begin,
            op->range.end);
      setErrorCodeOfOp(op, StorageClientCode::kInvalidArg);
      continue;
    }
    validOps.push_back(op);
  }
  return validOps;
}

}  // namespace hf3fs::storage::client::blob