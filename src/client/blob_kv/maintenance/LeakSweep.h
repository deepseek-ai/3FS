#pragma once

#include <folly/container/F14Map.h>
#include <optional>
#include <span>
#include <vector>

#include "client/blob_kv/Compaction.h"
#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/TableScan.h"
#include "client/blob_kv/maintenance/ServiceConfig.h"
#include "client/blob_kv/maintenance/ServiceSchedule.h"

namespace hf3fs::blob_kv::maintenance {

// A leak sweep goes through a table's HDD chains (sorted by ID) in order, through a window of the first unfinished
// ones. Its progress record keeps a watermark (every chain below it is done) and the window's positions, so neither
// the record nor the process state grows with the chain count. A chain is matched by ID; one that a chain table
// version adds below the watermark waits for the next sweep.

// Cursors for one step: chains below the watermark are done, the window resumes from the record, and the chains
// after the window are held back (never ready) for this step.
inline std::vector<ChainScanCursor> leakSweepCursors(const LeakSweepProgress &sweep,
                                                     std::span<const flat::ChainId> chains,
                                                     size_t window) {
  folly::F14FastMap<uint32_t, const LeakSweepChainCursor *> saved;
  for (const auto &cursor : sweep.cursors) saved.emplace(cursor.chainId, &cursor);
  std::vector<ChainScanCursor> cursors(chains.size());
  for (size_t i = 0, open = 0; i < chains.size(); ++i) {
    const auto id = chains[i].toUnderType();
    auto &cursor = cursors[i];
    if (id < sweep.doneBelow) {
      cursor.done = true;
    } else if (open++ >= window) {
      cursor.retryAfter = SteadyClock::time_point::max();
    } else if (const auto it = saved.find(id); it != saved.end()) {
      const auto &stored = *it->second;
      cursor.done = stored.done;
      if (!stored.end.empty()) cursor.end = ChunkId(stored.end);
    }
  }
  return cursors;
}

// After a step that started at `stepStartedAt`: a window chain whose listing failed during the step (its backoff was
// set since, whether or not it has passed) is skipped for this sweep, since the sweep needs no strict order and the
// next one lists it again. A chain that fails every step, such as one with a corrupt saved position, so cannot hold
// the sweep. Saves the new watermark and window into `sweep`. Returns the skipped chains; the sweep is complete when
// every cursor is done.
inline std::vector<flat::ChainId> saveLeakSweepCursors(LeakSweepProgress &sweep,
                                                       std::span<const flat::ChainId> chains,
                                                       std::span<ChainScanCursor> cursors,
                                                       size_t window,
                                                       SteadyClock::time_point stepStartedAt) {
  std::vector<flat::ChainId> skipped;
  for (size_t i = 0; i < cursors.size(); ++i) {
    auto &cursor = cursors[i];
    const bool failed = cursor.retryAfter != SteadyClock::time_point::max() && cursor.retryAfter > stepStartedAt;
    if (cursor.done || !failed) continue;
    cursor.done = true;
    skipped.push_back(chains[i]);
  }
  size_t first = 0;
  while (first < cursors.size() && cursors[first].done) ++first;
  sweep.doneBelow = first < chains.size() ? chains[first].toUnderType() : 0;
  sweep.cursors.clear();
  for (size_t i = first; i < cursors.size() && i < first + window; ++i) {
    const auto &cursor = cursors[i];
    if (!cursor.done && !cursor.end) continue;
    sweep.cursors.push_back({.chainId = chains[i].toUnderType(),
                             .end = cursor.end ? cursor.end->data() : std::string{},
                             .done = cursor.done});
  }
  return skipped;
}

// Whether a table's leak sweep runs now: its progress record is unread or absent (`record` null), a sweep is under way,
// or the wait since the last sweep has passed. The stored wait is clamped to the current bounds, so a hot update of
// leak_sweep.min_interval / leak_sweep.max_interval applies to it at once.
inline bool shouldSweepLeaks(const LeakSweepLoopConfig &sweep, const TableLeakSweepRecord *record, UtcTime now) {
  if (!record) return true;
  // Same order as nextLeakSweepInterval: a lower bound above the upper one wins.
  const int64_t wait = std::max(int64_t(sweep.min_interval().asUs().count()),
                                std::min(int64_t(sweep.max_interval().asUs().count()), record->intervalUs));
  return record->current.startedAtUs || now.toMicroseconds() - record->lastCompletedAtUs >= wait;
}

// The record a step continues: the stored one (nullopt: the table's first sweep, which adapts leak_sweep.interval),
// with a sweep started at `now` unless one is under way.
inline TableLeakSweepRecord startSweep(const std::optional<TableLeakSweepRecord> &stored,
                                       const LeakSweepLoopConfig &config,
                                       UtcTime now) {
  auto record = stored.value_or(TableLeakSweepRecord{.intervalUs = config.interval().asUs().count()});
  if (!record.current.startedAtUs) record.current = {.startedAtUs = now.toMicroseconds()};
  return record;
}

// Adds what a step's inventory pass checked, retired and failed to check to the sweep. A chunk whose Candidate changed
// under the pass (a conflict) kept none of its retirements: like an error, it keeps the next sweep from waiting longer.
inline void absorbStep(LeakSweepProgress &sweep, const CompactionResult &result) {
  sweep.entries += result.entriesChecked;
  sweep.retired += result.entriesRetired;
  sweep.errors += result.errors + result.conflicts;
}

// Ends the sweep at `now`: keeps its result, and returns the wait before the next one (nextLeakSweepInterval), which
// the record keeps too.
inline Duration finishSweep(TableLeakSweepRecord &record, const LeakSweepLoopConfig &config, UtcTime now) {
  const auto &sweep = record.current;
  const auto interval = nextLeakSweepInterval(config,
                                              Duration(std::chrono::microseconds(record.intervalUs)),
                                              sweep.entries,
                                              sweep.retired,
                                              sweep.errors);
  record.intervalUs = interval.asUs().count();
  record.lastCompletedAtUs = now.toMicroseconds();
  record.lastEntries = sweep.entries;
  record.lastRetired = sweep.retired;
  record.current = {};
  return interval;
}

}  // namespace hf3fs::blob_kv::maintenance
