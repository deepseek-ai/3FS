#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <folly/Synchronized.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/coro/Sleep.h>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "client/blob_kv/CandidateMaintenance.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/maintenance/ServiceSchedule.h"
#include "client/blob_kv/maintenance/StatsJournal.h"
#include "client/blob_kv/maintenance/TableDirectory.h"
#include "common/utils/Duration.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"

namespace hf3fs::blob_kv::maintenance {

inline constexpr size_t kDefaultReclaimQueueCapacity = 1'000'000;
inline constexpr auto kFastReclaimPollInterval = std::chrono::seconds(10);

struct ReclaimQueueEntry {
  ChunkId candidateId;
  uint64_t readyAtUs = 0;  // UTC microseconds: unreferencedSinceUs + reclaimGrace.
};

struct ReclaimTableBatch {
  Uuid table;
  std::vector<ChunkId> candidateIds;
};

// Bounded per-table in-memory FIFO hint queue of Candidates that transitioned to fullyRetired / zeroObserved inside
// this process. Candidate records in KeyStore remain the single source of truth:
// - FastReclaim pops one table's due batch at a time (round-robin across tables) and calls `Client::reclaimCandidates`
//   (point read + ETag CAS delete), so stale or concurrently reclaimed hints are harmless (multi-instance safe).
// - Process restarts, CLI transitions, and queue-full drops are caught by the periodic full Reclaim sweep.
class ReclaimQueue {
 public:
  explicit ReclaimQueue(size_t maxEntries)
      : maxEntries_(maxEntries) {}

  void push(Uuid table, std::span<const ReclaimCandidateHint> hints, Duration grace) {
    if (hints.empty()) {
      return;
    }
    const auto graceUs = static_cast<uint64_t>(grace.asUs().count());
    uint64_t newlyDropped = 0;
    uint64_t totalDropped = 0;
    {
      auto state = state_.wlock();
      auto *entries = state->totalEntries < maxEntries_ ? &state->tables[table] : nullptr;
      for (const auto &hint : hints) {
        if (state->totalEntries >= maxEntries_) {
          ++state->dropped;
          ++newlyDropped;
          continue;
        }
        entries->push_back(
            ReclaimQueueEntry{.candidateId = hint.candidateId, .readyAtUs = hint.unreferencedSinceUs + graceUs});
        ++state->totalEntries;
      }
      totalDropped = state->dropped;
    }
    if (newlyDropped > 0) {
      static const auto kFastReclaimTag = monitor::instanceTagSet("fast_reclaim");
      reclaim_queue_dropped.addSample(static_cast<int64_t>(newlyDropped), kFastReclaimTag);
      XLOGF_EVERY_MS(WARN,
                     60'000,
                     "ReclaimQueue full (capacity={}), dropped={} hints total; safety-net sweep will reclaim them",
                     maxEntries_,
                     totalDropped);
    }
  }

  // Pops up to `maxCount` due front entries (`readyAtUs <= nowUs`) from the next table in round-robin order.
  // Per-table queues prevent one table from head-of-line blocking or starving another.
  std::optional<ReclaimTableBatch> popDue(uint64_t nowUs, size_t maxCount) {
    if (maxCount == 0) {
      return std::nullopt;
    }
    auto state = state_.wlock();
    if (state->tables.empty()) {
      return std::nullopt;
    }
    auto it = state->tables.upper_bound(state->lastPoppedTable);
    for (size_t checked = 0; checked < state->tables.size(); ++checked) {
      if (it == state->tables.end()) {
        it = state->tables.begin();
      }
      auto &entries = it->second;
      if (!entries.empty() && entries.front().readyAtUs <= nowUs) {
        ReclaimTableBatch batch{.table = it->first};
        while (!entries.empty() && batch.candidateIds.size() < maxCount && entries.front().readyAtUs <= nowUs) {
          batch.candidateIds.push_back(std::move(entries.front().candidateId));
          entries.pop_front();
          --state->totalEntries;
        }
        state->lastPoppedTable = it->first;
        if (entries.empty()) {
          state->tables.erase(it);
        }
        return batch;
      }
      ++it;
    }
    return std::nullopt;
  }

  // Drops hints belonging to tables that are no longer maintained in O(num_tables).
  void retain(const folly::F14FastSet<Uuid> &maintained) {
    auto state = state_.wlock();
    for (auto it = state->tables.begin(); it != state->tables.end();) {
      if (!maintained.contains(it->first)) {
        state->totalEntries -= it->second.size();
        it = state->tables.erase(it);
      } else {
        ++it;
      }
    }
  }

  size_t size() const { return state_.rlock()->totalEntries; }
  uint64_t droppedCount() const { return state_.rlock()->dropped; }

 private:
  struct State {
    std::map<Uuid, std::deque<ReclaimQueueEntry>> tables;
    Uuid lastPoppedTable{};
    size_t totalEntries = 0;
    uint64_t dropped = 0;
  };

  const size_t maxEntries_;
  folly::Synchronized<State> state_;
};

// Shared kReclaim pass options for both the full-table Reclaim loop and FastReclaim, so selection and grace stay
// identical.
inline CandidatePassOptions reclaimPassOptions(TableMode mode, const TableScanOptions &scan) {
  return CandidatePassOptions{
      .mode = CandidatePassOptions::Mode::kReclaim,
      .selection = mode == TableMode::kJournaled ? CandidatePassOptions::Selection::kFullyRetired
                                                 : CandidatePassOptions::Selection::kReadyToReclaim,
      .scan = scan,
      .reclaimGrace = kCandidateReclaimGrace,
  };
}

// Drains due hints from `queue` one table batch at a time (round-robin) and reclaims them directly by ChunkId.
inline CoTask<void> runFastReclaimLoop(internal::Runtime &runtime,
                                       const TableDirectory &directory,
                                       ReclaimQueue &queue,
                                       StatsJournalBuffer &journal,
                                       const std::atomic<bool> &stop) {
  std::shared_ptr<const DiscoveredTables> lastPruned;
  static const auto kFastReclaimTag = monitor::instanceTagSet("fast_reclaim");
  while (!stop.load(std::memory_order_relaxed)) {
    reclaim_queue_size.addSample(static_cast<int64_t>(queue.size()), kFastReclaimTag);
    const auto config = runtime.maintenanceConfig().clone();
    const uint32_t concurrency = fastReclaimConcurrency(config);
    const auto discovered = directory.tables();
    if (concurrency == 0 || !discovered || discovered->requested != config.tables() ||
        !discovered->fresh(SteadyClock::now())) {
      co_await folly::coro::sleep(kFastReclaimPollInterval);
      continue;
    }
    if (discovered != lastPruned) {
      folly::F14FastSet<Uuid> present;
      for (const auto &table : discovered->tables) {
        present.insert(table.record.id);
      }
      queue.retain(present);
      lastPruned = discovered;
    }
    const auto nowUs = static_cast<uint64_t>(std::max<int64_t>(0, UtcTime::now().toMicroseconds()));
    auto batch = queue.popDue(nowUs, concurrency);
    if (!batch) {
      co_await folly::coro::sleep(kFastReclaimPollInterval);
      continue;
    }
    const auto it = std::find_if(discovered->tables.begin(), discovered->tables.end(), [&](const MaintainedTable &t) {
      return t.record.id == batch->table;
    });
    if (it == discovered->tables.end() || it->mode == TableMode::kUnknown) {
      continue;
    }
    auto layout = runtime.tableConfig(it->record);
    if (!layout) {
      XLOGF(WARN, "FastReclaim table={} layout failed: {}", it->record.name, layout.error());
      continue;
    }
    const TableScanOptions scan{
        .pageSize = config.page_size(),
        .chainConcurrency = concurrency,
        .timeoutUs = std::min(uint64_t(config.batch_timeout().asUs().count()), runtime.config().max_timeout_us()),
        .pagesPerChain = 0,
    };
    TableStatsDelta journalDelta;
    auto result = co_await runtime.client().reclaimCandidates(it->record.id,
                                                              *layout,
                                                              batch->candidateIds,
                                                              reclaimPassOptions(it->mode, scan),
                                                              stop,
                                                              journalDelta);
    journal.add(it->record, journalDelta);
    if (!result) {
      XLOGF(WARN,
            "FastReclaim table={} count={} failed: {}",
            it->record.name,
            batch->candidateIds.size(),
            result.error());
    } else {
      XLOGF_IF(INFO,
               result->blobsRemoved || result->candidatesRemoved || result->skipped,
               "FastReclaim table={} candidates={} removed={} candidates_removed={} deferred={} skipped={}",
               it->record.name,
               batch->candidateIds.size(),
               result->blobsRemoved,
               result->candidatesRemoved,
               result->deferred,
               result->skipped);
    }
  }
}

}  // namespace hf3fs::blob_kv::maintenance
