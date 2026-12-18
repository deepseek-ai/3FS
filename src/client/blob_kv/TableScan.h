#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/storage/Common.h"

namespace hf3fs::blob_kv {

inline constexpr uint32_t kMaxTableScanPageSize = 4096;

// Both stores list [begin, end) in descending order.
inline Result<Void> validateScanPage(std::span<const storage::ChunkMeta> entries,
                                     bool more,
                                     const storage::ChunkId &begin,
                                     const storage::ChunkId &end) {
  if (more && entries.empty()) return makeError(StatusCode::kDataCorruption, "Empty unfinished scan page");
  const storage::ChunkId *previous = &end;
  for (const auto &entry : entries) {
    if (entry.chunkId < begin || entry.chunkId >= *previous) {
      return makeError(StatusCode::kDataCorruption, "Invalid scan page order/range");
    }
    previous = &entry.chunkId;
  }
  return Void{};
}

struct TableScanOptions {
  uint32_t pageSize = 256;
  uint32_t chainConcurrency = 8;
  uint64_t timeoutUs = (1_h).asUs().count();
  uint32_t pagesPerChain = 0;  // 0 scans to the end; slices require caller-owned progress.

  Result<Void> validate() const {
    if (!pageSize || pageSize > kMaxTableScanPageSize || !chainConcurrency || !timeoutUs) {
      return makeError(StatusCode::kInvalidArg, "Invalid table scan page size, concurrency or timeout");
    }
    return Void{};
  }

  Result<Void> validateCursors(size_t cursorCount, size_t chainCount) const {
    if ((pagesPerChain && !cursorCount) || (cursorCount && cursorCount != chainCount)) {
      return makeError(StatusCode::kInvalidArg, "Scan slices require one cursor per chain");
    }
    return Void{};
  }
};

// In-memory progress for one scan range. Not valid across runtime restarts.
struct ChainScanCursor {
  std::optional<storage::ChunkId> end;
  bool done = false;
  SteadyClock::time_point retryAfter{};

  bool ready() const { return !done && SteadyClock::now() >= retryAfter; }
  void retryLater() { retryAfter = SteadyClock::now() + std::chrono::seconds(10); }

  Result<Void> validateRange(const storage::ChunkId &begin, const storage::ChunkId &rangeEnd) const {
    if (end && (*end <= begin || *end > rangeEnd)) {
      return makeError(StatusCode::kInvalidArg, "Scan cursor outside table range");
    }
    return Void{};
  }
};

inline bool scanComplete(std::span<const ChainScanCursor> cursors) {
  return std::all_of(cursors.begin(), cursors.end(), [](const auto &cursor) { return cursor.done; });
}

template <typename Ranges, typename Cursor>
inline std::vector<size_t> selectScanChains(const Ranges &ranges, const TableScanOptions &options, Cursor cursor) {
  std::vector<size_t> active;
  for (size_t i = 0; i < ranges.size(); ++i) {
    if (std::invoke(cursor, ranges[i]).ready()) active.push_back(i);
  }
  // Even an expired retry must not repeatedly displace untouched ranges.
  std::stable_sort(active.begin(), active.end(), [&](size_t a, size_t b) {
    return std::invoke(cursor, ranges[a]).retryAfter < std::invoke(cursor, ranges[b]).retryAfter;
  });
  if (options.pagesPerChain && active.size() > options.chainConcurrency) active.resize(options.chainConcurrency);
  return active;
}

}  // namespace hf3fs::blob_kv
