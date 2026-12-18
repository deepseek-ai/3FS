#pragma once

#include <atomic>
#include <folly/Synchronized.h>
#include <folly/container/F14Map.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <functional>
#include <utility>
#include <vector>

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/TableStats.h"
#include "client/blob_kv/internal/Runtime.h"
#include "client/blob_kv/maintenance/ServiceSchedule.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Uuid.h"

namespace hf3fs::blob_kv::maintenance {

// The service's stats journal changes per table, held in memory between merges into the stored statistics. Passes
// add their changes; run() merges them all once every kJournalMergeInterval, and mergeAtExit() once more after the
// loops stopped. A table whose merge fails keeps its changes for the next merge, so a CAS conflict on a busy table
// delays changes instead of losing them.
class StatsJournalBuffer {
 public:
  using Merge = std::function<CoTryTask<void>(Uuid, const TableFeatures &, const TableStatsDelta &)>;

  explicit StatsJournalBuffer(Merge merge)
      : merge_(std::move(merge)) {}

  void add(const TableRecord &table, const TableStatsDelta &delta) {
    if (delta.empty()) {
      return;
    }
    auto pending = pending_.wlock();
    auto &entry = (*pending)[table.id];
    entry.features |= table.features;
    entry.delta += delta;
  }

  // A scan of this process replaced the table's counts. They already include what the held changes add, which
  // happened before the scan completed: merging them as well would count them twice.
  void discard(Uuid table) { pending_.wlock()->erase(table); }

  // Merges every table's changes, kCatalogConcurrency tables at a time, and returns how many tables failed. A failed
  // table keeps its changes, together with any added meanwhile, for the next call.
  CoTask<size_t> mergeAll() {
    std::vector<std::pair<Uuid, PendingEntry>> taken;
    {
      auto pending = pending_.wlock();
      taken.assign(pending->begin(), pending->end());
      pending->clear();
    }
    if (taken.empty()) {
      co_return 0;
    }
    std::vector<CoTryTask<void>> tasks;
    tasks.reserve(taken.size());
    for (const auto &[table, entry] : taken) {
      tasks.push_back(merge_(table, entry.features, entry.delta));
    }
    // A merge that throws (cancelled at shutdown) keeps its changes like one that fails.
    auto merged = co_await folly::coro::collectAllTryWindowed(std::move(tasks), kCatalogConcurrency);
    size_t failed = 0;
    auto pending = pending_.wlock();
    for (size_t i = 0; i < taken.size(); ++i) {
      if (merged[i].hasValue() && merged[i].value()) {
        continue;
      }
      auto &entry = (*pending)[taken[i].first];
      entry.features |= taken[i].second.features;
      entry.delta += taken[i].second.delta;
      ++failed;
    }
    co_return failed;
  }

  // Merges once every kJournalMergeInterval until `stop`.
  CoTask<void> run(const std::atomic<bool> &stop) {
    auto next = SteadyClock::now() + kJournalMergeInterval;
    while (!stop.load(std::memory_order_relaxed)) {
      if (SteadyClock::now() < next) {
        co_await folly::coro::sleep(kScheduleInterval);
        continue;
      }
      co_await mergeAll();
      next = SteadyClock::now() + kJournalMergeInterval;
    }
  }

  // The last merge, once the loops stopped adding changes. What fails then is lost.
  CoTask<void> mergeAtExit() {
    if (const auto failed = co_await mergeAll()) {
      XLOGF(WARN, "Stats journal changes of {} tables are lost at exit; the next scans correct their counts", failed);
    }
  }

 private:
  struct PendingEntry {
    TableFeatures features;
    TableStatsDelta delta;
  };

  const Merge merge_;
  folly::Synchronized<folly::F14FastMap<Uuid, PendingEntry>> pending_;
};

// Merges a table's changes into its stored statistics through the Catalog. A failure is a `stats` issue.
inline StatsJournalBuffer::Merge catalogStatsMerge(internal::Runtime &runtime) {
  return [&runtime](Uuid table, const TableFeatures &features, const TableStatsDelta &delta) -> CoTryTask<void> {
    TableCatalog catalog(runtime.client().keyStore());
    auto merged = co_await catalog.mergeStats(table, features, delta, Client::makeUserInfo(), catalogDeadline());
    if (!merged) {
      recordMaintenanceIssue(table, "stats", merged.error());
      XLOGF(WARN,
            "Stats journal merge failed, keeping the changes for the next one: table={} error={}",
            table,
            merged.error());
    }
    co_return merged;
  };
}

}  // namespace hf3fs::blob_kv::maintenance
