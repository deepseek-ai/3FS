#pragma once

#include <algorithm>
#include <atomic>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/coro/Sleep.h>
#include <functional>
#include <memory>
#include <span>

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/internal/Runtime.h"
#include "client/blob_kv/maintenance/ReclaimQueue.h"
#include "client/blob_kv/maintenance/ServiceSchedule.h"
#include "client/blob_kv/maintenance/StatsJournal.h"
#include "client/blob_kv/maintenance/TableDirectory.h"

namespace hf3fs::blob_kv::maintenance {

// A maintenance loop goes over every table of the directory: one step of one table at a time, in turn, under a
// configuration snapshot taken for that step. The loop owns the waits: a failed step makes the table wait
// kRetryInterval, a finished round the maintainer's roundInterval. What the loops differ in is a TableMaintainer, one
// per table, holding what its loop remembers of the table between steps.

// What maintainers use besides the table and the step's configuration; all of it outlives the loops.
struct MaintainerDeps {
  internal::Runtime &runtime;
  TableActivity &activity;
  StatsJournalBuffer &journal;  // Takes the passes' stats journal changes, also from failed passes.
  const std::atomic<bool> &stop;
  ReclaimQueue &reclaimQueue;  // Fast-reclaim hint queue owned by the service.
};

// Where a maintainer's round over a table stands after a step.
enum class RoundProgress { kInProgress, kFinished };

// One loop's progress on one table. Created when the table enters the directory, dropped when it leaves.
class TableMaintainer {
 public:
  explicit TableMaintainer(const MaintainerDeps &deps)
      : deps_(deps) {}
  virtual ~TableMaintainer() = default;

  // The directory read the table again (and after creation): its mode or stored statistics may have changed.
  virtual void refresh(const MaintainedTable &) {}
  // The wait after a finished round. Zero: none, and shouldRunStep alone decides from what the maintainer stores
  // (Stats, leak sweeps).
  virtual Duration roundInterval(const ServiceConfig &config) const = 0;
  // Asked only once the loop's own waits have passed (kRetryInterval after a failure, roundInterval after a round):
  // whether this table has anything to do now. Each loop decides from what only it knows, e.g. Candidate, Reclaim and
  // Compaction skip an idle table, Stats and leak sweeps check their stored records. A table whose statistics record
  // was never read (TableMode::kUnknown) is not known to have a stats journal yet: only Pending runs on it.
  virtual bool shouldRunStep(const MaintainedTable &table, const ServiceConfig &config) const = 0;
  // One bounded step under `config`, this step's snapshot; `scan` holds the pages, the loop's concurrency and the
  // deadline shared by the whole step. The maintainer closes a finished round itself (reports it, starts the next from
  // the beginning) before returning kFinished. A failure makes the table wait kRetryInterval; its progress is kept.
  virtual CoTryTask<RoundProgress> runStep(const MaintainedTable &table,
                                           const ServiceConfig &config,
                                           const TableScanOptions &scan) = 0;

 protected:
  Result<TableConfig> tableLayout(const MaintainedTable &table) const {
    return deps_.runtime.tableConfig(table.record);
  }

  // Runs a Pending/Candidate/Reclaim pass on `cursors`. Stats journal deltas (including from failed passes) wait for
  // the next merge. Wakes loops sleeping on this table if Candidates were (or may have been) written.
  CoTryTask<CandidatePassResult> runPass(const MaintainedTable &table,
                                         const TableConfig &layout,
                                         const CandidatePassOptions &options,
                                         std::span<ChainScanCursor> cursors) {
    CandidatePassOptions passOptions = options;
    passOptions.collectReclaimHints = fastReclaimConcurrency(deps_.runtime.maintenanceConfig()) > 0;
    TableStatsDelta journalDelta;
    auto result = co_await deps_.runtime.client()
                      .maintainCandidates(table.record.id, layout, passOptions, deps_.stop, cursors, journalDelta);
    deps_.journal.add(table.record, journalDelta);
    if (mayHaveWrittenCandidates(result)) {
      deps_.activity.noteCandidates(table.record.id);
    }
    CO_RETURN_ON_ERROR(result);
    enqueueReclaimHints(table.record.id, &result->reclaimHints);
    XLOGF_IF(INFO,
             result->scanned || result->skipped || result->blobsRemoved,
             "Candidate table={} work={} scanned={} updated={} pending_finished={} missing={} deferred={} skipped={} "
             "blobs_removed={}",
             table.record.name,
             options.workName(),
             result->scanned,
             result->updated,
             result->pendingFinished,
             result->missing,
             result->deferred,
             result->skipped,
             result->blobsRemoved);
    co_return result;
  }

  // Runs a Compaction or HDD inventory pass on `cursors`. Stats journal deltas wait for the next merge; wakes loops
  // sleeping on this table if Candidates were (or may have been) written.
  CoTryTask<CompactionResult> runPass(const MaintainedTable &table,
                                      const TableConfig &layout,
                                      const CompactionOptions &options,
                                      std::span<ChainScanCursor> cursors) {
    CompactionOptions passOptions = options;
    passOptions.collectReclaimHints = fastReclaimConcurrency(deps_.runtime.maintenanceConfig()) > 0;
    TableStatsDelta journalDelta;
    auto result = co_await deps_.runtime.client()
                      .compactTable(table.record.id, layout, passOptions, deps_.stop, cursors, journalDelta);
    deps_.journal.add(table.record, journalDelta);
    if (mayHaveWrittenCandidates(result)) {
      deps_.activity.noteCandidates(table.record.id);
    }
    CO_RETURN_ON_ERROR(result);
    enqueueReclaimHints(table.record.id, &result->reclaimHints);
    co_return result;
  }

  const MaintainerDeps deps_;

 private:
  // Transfers per-step hints into the bounded service queue and clears them from the step result so round totals
  // (`CandidateMaintainer::totals_ += *result`) never retain unbounded hints in memory.
  void enqueueReclaimHints(Uuid table, std::vector<ReclaimCandidateHint> *hints) {
    if (!hints->empty() && fastReclaimConcurrency(deps_.runtime.maintenanceConfig()) > 0) {
      deps_.reclaimQueue.push(table, *hints, kCandidateReclaimGrace);
    }
    hints->clear();
  }

  // Whether a pass wrote Candidates (`updated > 0`), or failed mid-way after possibly writing some:
  // - `!result`: whole pass aborted (e.g. timeout/stop) after earlier chunks may have persisted Candidate updates;
  // - `skipped > 0`: in sliced multi-chain scans, a chain failing on a later page records `++skipped` and drops its
  //   earlier pages' `updated` count; a chunk failing after persisting an observation also records `skipped`.
  static bool mayHaveWrittenCandidates(const Result<CandidatePassResult> &result) {
    return !result || result->updated > 0 || result->skipped > 0;
  }

  static bool mayHaveWrittenCandidates(const Result<CompactionResult> &result) {
    return !result || result->candidatesUpdated > 0 || result->errors > 0;
  }
};

using MaintainerFactory = std::function<std::unique_ptr<TableMaintainer>()>;

inline TableScanOptions stepScanOptions(const internal::Runtime &runtime,
                                        const ServiceConfig &config,
                                        uint32_t concurrency) {
  // A step is one bounded operation, including source reads, packing and all publications. Only tail source IDs, not
  // old KeyRecords or buffers, cross steps.
  return TableScanOptions{
      .pageSize = config.page_size(),
      .chainConcurrency = concurrency,
      .timeoutUs = std::min(uint64_t(config.batch_timeout().asUs().count()), runtime.config().max_timeout_us()),
      .pagesPerChain = config.pages_per_chain(),
  };
}

inline bool maintains(const DiscoveredTables &tables, Uuid table) {
  return std::any_of(tables.tables.begin(), tables.tables.end(), [&](const auto &maintained) {
    return maintained.record.id == table;
  });
}

// Discovers the tables from the directory, goes through them in turn with one step each, and sleeps when no table is
// ready. Each table's maintainer comes from `newMaintainer`.
inline CoTask<void> runMaintenanceLoop(const MaintainerDeps &deps,
                                       const TableDirectory &directory,
                                       MaintenanceLoop loop,
                                       MaintainerFactory newMaintainer) {
  auto &runtime = deps.runtime;
  const auto &stop = deps.stop;
  struct ScheduledTable {
    const MaintainedTable *maintained = nullptr;  // In `discovered`.
    TableWaits waits;
    std::unique_ptr<TableMaintainer> maintainer;
  };
  folly::F14FastMap<Uuid, ScheduledTable> scheduled;
  std::shared_ptr<const DiscoveredTables> discovered;
  std::optional<LoopSchedule> previousSchedule;
  const auto readDirectory = [&] {
    return loop == MaintenanceLoop::kPurge ? directory.purgableTables() : directory.tables();
  };
  const auto readyForStep = [&](const ScheduledTable &table, const ServiceConfig &config) {
    return table.waits.ready(SteadyClock::now(), table.maintainer->roundInterval(config)) &&
           table.maintainer->shouldRunStep(*table.maintained, config);
  };
  while (!stop.load(std::memory_order_relaxed)) {
    const auto config = runtime.maintenanceConfig().clone();
    const LoopSchedule schedule = loopSchedule(config, loop);
    if (!previousSchedule || *previousSchedule != schedule) {
      XLOGF(INFO,
            "Maintenance schedule: work={} concurrency={} interval={} enabled={}",
            schedule.name,
            schedule.concurrency,
            schedule.interval,
            schedule.enabled());
      previousSchedule = schedule;
    }
    const auto latest = readDirectory();
    // Wait for a fresh discovery of the current allowlist.
    if (!schedule.enabled() || !latest || latest->requested != config.tables() || !latest->fresh(SteadyClock::now())) {
      co_await folly::coro::sleep(kScheduleInterval);
      continue;
    }
    if (latest != discovered) {
      discovered = latest;
      folly::F14FastSet<Uuid> present;
      for (const auto &table : discovered->tables) {
        present.insert(table.record.id);
        auto [it, inserted] = scheduled.try_emplace(table.record.id);
        auto &scheduledTable = it->second;
        if (inserted) scheduledTable.maintainer = newMaintainer();
        scheduledTable.maintained = &table;
        scheduledTable.maintainer->refresh(table);
      }
      for (auto it = scheduled.begin(); it != scheduled.end();) {
        if (!present.contains(it->first))
          it = scheduled.erase(it);
        else
          ++it;
      }
    }
    // One cycle over the tables: its length is how long a ready table can wait for its turn.
    const auto cycleStartedAt = SteadyClock::now();
    size_t steps = 0;
    bool cycleComplete = true;
    for (auto &[id, table] : scheduled) {
      if (stop.load(std::memory_order_relaxed)) co_return;
      const auto stepConfig = runtime.maintenanceConfig().clone();
      const LoopSchedule stepSchedule = loopSchedule(stepConfig, loop);
      // Rediscover before scheduling another table after an allowlist change.
      if (stepConfig.tables() != config.tables() || !stepSchedule.enabled()) {
        cycleComplete = false;
        break;
      }
      if (!readyForStep(table, stepConfig)) continue;
      // A cycle over many tables can be long: stop if the Catalog snapshot expired, and skip a table that a newer
      // discovery no longer maintains (archived or deleted since).
      const auto current = readDirectory();
      if (!current || !current->fresh(SteadyClock::now())) {
        cycleComplete = false;
        break;
      }
      if (current != discovered && !maintains(*current, id)) continue;
      table.waits.startStep();
      const auto scan = stepScanOptions(runtime, stepConfig, stepSchedule.concurrency);
      const auto metricTags = monitor::instanceTagSet(std::string(stepSchedule.metric));
      const auto stepStartedAt = SteadyClock::now();
      auto result = co_await table.maintainer->runStep(*table.maintained, stepConfig, scan);
      maintenance_step_latency.addSample(SteadyClock::now() - stepStartedAt, metricTags);
      ++steps;
      if (!result) {
        maintenance_step_failures.addSample(
            1,
            metricTags.newTagSet(monitor::TagKey::kStatusCode, StatusCode::toString(result.error().code())));
        XLOGF(ERR,
              "Maintenance table={} work={} failed: {}",
              table.maintained->record.name,
              stepSchedule.name,
              result.error());
        table.waits.retryAfter = SteadyClock::now() + kRetryInterval;
      } else if (*result == RoundProgress::kFinished) {
        table.waits.roundFinishedAt = SteadyClock::now();
      }
    }
    if (cycleComplete && steps) {
      maintenance_cycle_latency.addSample(SteadyClock::now() - cycleStartedAt,
                                          monitor::instanceTagSet(std::string(schedule.metric)));
    }
    // A step is a fairness/checkpoint boundary, not a throttle between pages.
    const auto nextConfig = runtime.maintenanceConfig().clone();
    const bool ready = loopSchedule(nextConfig, loop).enabled() &&
                       std::any_of(scheduled.begin(), scheduled.end(), [&](const auto &idAndTable) {
                         return readyForStep(idAndTable.second, nextConfig);
                       });
    if (!ready) co_await folly::coro::sleep(kScheduleInterval);
  }
}

}  // namespace hf3fs::blob_kv::maintenance
