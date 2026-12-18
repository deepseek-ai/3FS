#pragma once

#include <algorithm>
#include <chrono>
#include <optional>
#include <string_view>

#include "client/blob_kv/Deadline.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/TableCatalog.h"
#include "client/blob_kv/TableStats.h"
#include "client/blob_kv/maintenance/ServiceConfig.h"

namespace hf3fs::blob_kv::maintenance {

inline constexpr uint64_t kCatalogTimeoutUs = 30'000'000;
inline constexpr uint32_t kCatalogConcurrency = 64;
inline constexpr auto kCatalogRefreshInterval = std::chrono::minutes(5);
// Together with batch_timeout <= 5min, steps on a table deleted later finish well within kMinDeleteRetention (1h).
inline constexpr auto kMaxCatalogSnapshotAge = std::chrono::minutes(30);
inline constexpr auto kRetryInterval = std::chrono::seconds(10);
inline constexpr auto kScheduleInterval = std::chrono::seconds(1);
inline constexpr auto kJournalMergeInterval = std::chrono::seconds(60);

// Each Catalog request of the service gets its own deadline.
inline Deadline catalogDeadline() { return Deadline::fromTimeout(kCatalogTimeoutUs); }

// The service's maintenance loops. Each one goes over every table with its own TableMaintainer per table.
enum class MaintenanceLoop { kPending, kCandidate, kReclaim, kCompaction, kStats, kLeakSweep, kPurge };

// How a loop runs under one configuration snapshot: its interval and the concurrency of each step.
struct LoopSchedule {
  std::string_view name;    // In logs.
  std::string_view metric;  // The loop's metric instance.
  Duration interval;
  uint32_t concurrency;

  bool enabled() const { return interval > 0_s && concurrency != 0; }
  bool operator==(const LoopSchedule &) const = default;
};

// Concurrency budget for FastReclaim (zero when candidate.interval == 0, reclaim == false, or concurrency < 3).
inline uint32_t fastReclaimConcurrency(const ServiceConfig &config) {
  if (config.candidate().interval() == 0_s) {
    return 0;
  }
  return config.candidateFastReclaimConcurrency();
}

// Read from one snapshot, so interval, budget split and pass mode agree.
inline LoopSchedule loopSchedule(const ServiceConfig &config, MaintenanceLoop loop) {
  switch (loop) {
    case MaintenanceLoop::kPending:
      return {"Pending", "pending", config.pending().interval(), config.pending().concurrency()};
    case MaintenanceLoop::kCandidate:
      return {"Candidate", "candidate", config.candidate().interval(), config.candidateCheckConcurrency()};
    case MaintenanceLoop::kReclaim:
      // Slow safety-net sweep applies only while FastReclaim runs; otherwise this loop is the sole reclaimer.
      return {"Reclaim",
              "reclaim",
              fastReclaimConcurrency(config) > 0 ? config.candidate().reclaim_sweep_interval()
                                                 : config.candidate().interval(),
              config.candidateReclaimSweepConcurrency()};
    case MaintenanceLoop::kCompaction:
      return {"Compaction", "compaction", config.compaction().interval(), config.compaction().concurrency()};
    case MaintenanceLoop::kStats:
      // The loop runs while either kind of table scans; each table waits for its own interval (shouldScanStats).
      return {"Stats",
              "stats",
              std::max(config.stats().interval(), config.stats().calibrate_interval()),
              config.stats().concurrency()};
    case MaintenanceLoop::kLeakSweep:
      return {"LeakSweep", "leak_sweep", config.leak_sweep().interval(), config.leak_sweep().concurrency()};
    case MaintenanceLoop::kPurge:
      return {"Purge", kPurgeWork, config.purge().interval(), config.purge().concurrency()};
  }
  XLOG(FATAL, "Unknown maintenance loop");
}

// Whether the Purge loop should purge a table now: already `kPurged`, or `kDeleted` whose `expireAtUs` has passed.
inline bool shouldPurgeTable(const TableRecord &record, UtcTime now) {
  if (record.lifecycle.state == TableState::kPurged) return true;
  if (record.lifecycle.state != TableState::kDeleted) return false;
  const auto nowUs = static_cast<uint64_t>(std::max<int64_t>(0, now.toMicroseconds()));
  return record.lifecycle.expireAtUs > 0 && nowUs >= record.lifecycle.expireAtUs;
}

// The wait after a leak sweep for the next one. A sweep that retired more than leak_sweep.clean_ratio of the entries
// it checked halves it. Otherwise a sweep without errors doubles it; one with errors keeps it, since the chunks it
// failed to check may hold the leaks, and so does one that checked nothing (a new table's chunks are all too young),
// which is no evidence either way. Within the configured bounds.
inline Duration nextLeakSweepInterval(const LeakSweepLoopConfig &sweep,
                                      Duration interval,
                                      uint64_t checked,
                                      uint64_t retired,
                                      uint64_t errors) {
  const bool leaky = static_cast<double>(retired) > sweep.clean_ratio() * static_cast<double>(checked);
  const Duration next = leaky ? interval * 0.5 : errors || !checked ? interval : interval * 2;
  return std::max(sweep.min_interval(), std::min(sweep.max_interval(), next));
}

// How long after its last scan a table that saw Pendings scans again: a journaled table calibrates at
// stats.calibrate_interval; another at stats.interval, or stats.slow_scan_interval if that scan took longer than
// stats.slow_scan_threshold. Zero disables scans of that kind of table.
inline Duration statsScanInterval(const StatsLoopConfig &stats, bool journaled, const TableStatsRecord &stored) {
  if (journaled) return stats.calibrate_interval();
  const Duration base = stats.interval();
  const bool slow = stored.completedAtUs - stored.startedAtUs > stats.slow_scan_threshold().asUs().count();
  return base > 0_s && slow ? std::max(base, stats.slow_scan_interval()) : base;
}

// Whether Stats should scan a table now. `stored` is its statistics record (nullopt: none), `changed` whether Pendings
// were seen since that scan started (or it is not known), `createdAtUs` its TableRecord::createdAtUs. Times count
// from the stored scan completion, by any process, so a restart does not rescan early.
inline bool shouldScanStats(const StatsLoopConfig &stats,
                            bool journaled,
                            const std::optional<TableStatsRecord> &stored,
                            uint64_t createdAtUs,
                            bool changed,
                            UtcTime now) {
  if ((journaled ? stats.calibrate_interval() : stats.interval()) == 0_s) return false;
  if (!stored) return true;  // Count a new table, or one an older SDK created, at once.
  const Duration since{std::chrono::microseconds(now.toMicroseconds() - stored->completedAtUs)};
  if (journaled && isCreationRecord(*stored, createdAtUs)) return since >= stats.first_scan_after();
  const Duration interval = statsScanInterval(stats, journaled, *stored);
  return (changed && since >= interval) || since >= stats.max_interval();
}

// The wait after a table's Pending round: pending.interval, or max(pending.interval, pending.idle_interval) when that
// round listed no Pending. An Allocation waits pending_timeout_s anyway. Zero still disables the loop.
inline Duration pendingRoundInterval(const PendingLoopConfig &pending, bool lastRoundEmpty) {
  const Duration interval = pending.interval();
  if (interval == 0_s || !lastRoundEmpty) return interval;
  return std::max(interval, pending.idle_interval());
}

// A table's complete round, in one loop, that listed nothing.
struct EmptyRound {
  SteadyClock::time_point startedAt;
  SteadyClock::time_point completedAt;
};

// Whether a Candidate, Reclaim or Compaction loop skips a table now. `lastEmpty` is the loop's last complete round of
// the table if it listed no Candidates (nullopt: it listed some, or this process has not completed one); `activity`
// is when this process last saw something that can create Candidates of the table: Pendings listed, or Candidates
// written by Compaction or a leak sweep. The table is skipped while nothing happened since that round started, until
// idle_table_max_skip has passed since it completed. Without a Pending loop nothing is watched, and every table runs.
inline bool skipIdleTable(const ServiceConfig &config,
                          const std::optional<EmptyRound> &lastEmpty,
                          std::optional<SteadyClock::time_point> activity,
                          SteadyClock::time_point now) {
  if (!lastEmpty || config.pending().interval() == 0_s) return false;
  if (activity && *activity >= lastEmpty->startedAt) return false;
  return now - lastEmpty->completedAt < config.idle_table_max_skip().asUs();
}

// A table's last complete Candidate or Reclaim round that listed Candidates and deferred every one without error.
// Round bounds use SteadyClock (compared only with in-process activity and idle_table_max_skip); `dueUs` is UTC
// microseconds from persisted ChunkCandidateRecord timestamps (nullopt if none becomes due without a write).
struct DeferredRound {
  SteadyClock::time_point startedAt;
  SteadyClock::time_point completedAt;
  std::optional<uint64_t> dueUs;
};

// Whether a Candidate or Reclaim loop skips a non-empty table whose last round deferred every Candidate.
// Since `needsInspection` depends only on the record and current time, rescanning before `round->dueUs` would defer
// the same records unless a Candidate of the table was written since `round->startedAt` (`candidatesWritten` tracks
// writes by this process; idle_table_max_skip bounds the wait for external CLI writes).
inline bool skipUntilDue(const ServiceConfig &config,
                         const std::optional<DeferredRound> &round,
                         std::optional<SteadyClock::time_point> candidatesWritten,
                         SteadyClock::time_point now,
                         uint64_t nowUs) {
  if (!round) return false;
  if (candidatesWritten && *candidatesWritten >= round->startedAt) return false;
  if (round->dueUs && nowUs >= *round->dueUs) return false;
  return now - round->completedAt < config.idle_table_max_skip().asUs();
}

// A loop's waits for one table: the wait after a failed step, and the end of the last finished round.
struct TableWaits {
  std::optional<SteadyClock::time_point> roundFinishedAt;
  SteadyClock::time_point retryAfter{};

  // Whether the retry wait has passed and, between rounds, `roundInterval` since the last one. Zero waits for nothing.
  bool ready(SteadyClock::time_point now, Duration roundInterval) const {
    return now >= retryAfter && (!roundFinishedAt || now - *roundFinishedAt >= roundInterval.asUs());
  }

  void startStep() {
    // Once a round starts, changing its interval must not pause it between steps.
    roundFinishedAt.reset();
    retryAfter = {};
  }
};

}  // namespace hf3fs::blob_kv::maintenance
