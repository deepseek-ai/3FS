#pragma once

#include <atomic>
#include <folly/Synchronized.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <optional>

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/internal/Runtime.h"
#include "client/blob_kv/maintenance/ServiceSchedule.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"

namespace hf3fs::blob_kv::maintenance {

// In-memory per-table activity observed by this process, used by loop scheduling:
// - `pendingSince`: Stats rescans tables where the Pending loop listed Pendings since the last stored scan started.
// - `lastActivity`: Candidate, Reclaim and Compaction skip empty tables (`skipIdleTable`) until Pendings are listed or
//   Candidates are written.
// - `lastCandidatesWritten`: Candidate and Reclaim skip non-empty deferred tables (`skipUntilDue`) until due or until
//   any pass in this process writes (or may have written) a Candidate.
class TableActivity {
 public:
  // Marks that the Pending loop listed Pendings of the table (counts may change, and Candidates may follow).
  void notePending(Uuid table) {
    const auto utcNow = UtcTime::now();
    const auto now = SteadyClock::now();
    auto tables = tables_.wlock();
    auto &seen = (*tables)[table];
    seen.pendingAt = utcNow;
    seen.activityAt = now;
  }
  // Marks that any pass in this process wrote, or may have written (including failed steps/chunks), a Candidate.
  void noteCandidates(Uuid table) {
    const auto now = SteadyClock::now();
    auto tables = tables_.wlock();
    auto &seen = (*tables)[table];
    seen.activityAt = now;
    seen.candidatesAt = now;
  }

  // Whether Pendings were seen since `since` (a stored scan's start, by any process). Before this process started
  // nobody watched, so after a restart every table counts as changed once.
  bool pendingSince(Uuid table, UtcTime since) const {
    if (since < startedAt_) return true;
    const auto seen = lastSeen(table);
    return seen && seen->pendingAt && *seen->pendingAt > since;
  }
  // When something that can create Candidates of the table last happened; nullopt if never in this process.
  std::optional<SteadyClock::time_point> lastActivity(Uuid table) const {
    const auto seen = lastSeen(table);
    return seen ? seen->activityAt : std::nullopt;
  }
  // When this process last wrote (or may have written) a Candidate of the table; nullopt if never.
  std::optional<SteadyClock::time_point> lastCandidatesWritten(Uuid table) const {
    const auto seen = lastSeen(table);
    return seen ? seen->candidatesAt : std::nullopt;
  }

  // Forgets the tables no longer maintained.
  void retain(const folly::F14FastSet<Uuid> &maintained) {
    auto tables = tables_.wlock();
    for (auto it = tables->begin(); it != tables->end();) {
      if (maintained.contains(it->first))
        ++it;
      else
        it = tables->erase(it);
    }
  }

 private:
  struct LastSeen {
    std::optional<UtcTime> pendingAt;                     // Compared with stored scan starts, so UTC.
    std::optional<SteadyClock::time_point> activityAt;    // Compared with this process's own rounds only.
    std::optional<SteadyClock::time_point> candidatesAt;  // Likewise.
  };

  std::optional<LastSeen> lastSeen(Uuid table) const {
    auto tables = tables_.rlock();
    const auto it = tables->find(table);
    if (it == tables->end()) return std::nullopt;
    return it->second;
  }

  const UtcTime startedAt_ = UtcTime::now();
  folly::Synchronized<folly::F14FastMap<Uuid, LastSeen>> tables_;
};

inline CoTryTask<std::vector<TableRecord>> discoverTables(internal::Runtime &runtime,
                                                          const ServiceConfig &config,
                                                          const std::atomic<bool> &stop) {
  TableCatalog catalog(runtime.client().keyStore());
  std::vector<TableRecord> tables;
  if (!config.tables().empty()) {
    for (const auto &name : config.tables()) {
      if (stop.load(std::memory_order_relaxed)) co_return makeError(StatusCode::kInterrupted);
      auto table = co_await catalog.open(name, Client::makeUserInfo(), catalogDeadline());
      if (!table) {
        if (table.error().code() == StorageClientCode::kChunkNotFound) {
          XLOGF(WARN, "Maintenance table does not exist: {}", name);
          continue;
        }
        if (table.error().code() == StatusCode::kDataCorruption) {
          recordMaintenanceIssue(Uuid{}, "catalog", table.error());
          XLOGF(ERR, "Skipping unreadable maintenance table {}: {}", name, table.error());
          continue;
        }
      }
      CO_RETURN_ON_ERROR(table);
      tables.push_back(std::move(*table));
    }
  } else {
    const auto onCorrupt = [](const ChunkId &key, const Status &error) {
      recordMaintenanceIssue(Uuid{}, "catalog", error);
      XLOGF(ERR, "Skipping unreadable Catalog entry {}: {}", key, error);
    };
    std::string cursor;
    do {
      if (stop.load(std::memory_order_relaxed)) co_return makeError(StatusCode::kInterrupted);
      auto page = co_await catalog.list(cursor,
                                        kMaxCatalogPageSize,
                                        kCatalogConcurrency,
                                        Client::makeUserInfo(),
                                        catalogDeadline(),
                                        onCorrupt);
      CO_RETURN_ON_ERROR(page);
      for (auto &table : page->tables) tables.push_back(std::move(table));
      cursor = std::move(page->next);
    } while (!cursor.empty());
  }
  co_return tables;
}

// How the service maintains a table, from its stored statistics.
enum class TableMode {
  kUnknown,    // The statistics record was never read: only Pending runs.
  kScanned,    // No stats journal: Stats scans count the table, and Candidates are checked.
  kJournaled,  // The stats journal counts the table from creation or upgrade; Stats only calibrates.
};

// A table to maintain and what its stored statistics say about it, shared by every loop: one Catalog discovery and
// one statistics read per table per refresh, not one per loop.
struct MaintainedTable {
  TableRecord record{};
  TableMode mode = TableMode::kScanned;
  std::optional<TableStatsRecord> stats{};  // nullopt: the table has no statistics record, or it was not read.
};

static_assert(kMaxCatalogSnapshotAge + std::chrono::minutes(5) < std::chrono::nanoseconds(kMinDeleteRetention));

// The result of one discovery.
struct DiscoveredTables {
  SteadyClock::time_point discoveredAt = SteadyClock::now();
  std::vector<std::string> requested{};  // The allowlist these tables were discovered for.
  std::vector<MaintainedTable> tables{};

  bool fresh(SteadyClock::time_point now) const { return now - discoveredAt <= kMaxCatalogSnapshotAge; }
};

// A table classified from one read of its statistics record, and what to report about it.
struct TableClassification {
  MaintainedTable table;
  std::optional<Status>
      undecodable;                   // A `stats` issue: the table runs scanned, and its Stats scan replaces the record.
  std::optional<Status> readFailed;  // A `catalog` issue: the previous classification stands.
  bool journalLost = false;          // A `stats` issue: the table was journaled and is no longer.
};

// `previous` is the table's last classification in this process (null: none); `read` the statistics read.
inline TableClassification classifyTable(TableRecord record,
                                         const MaintainedTable *previous,
                                         Result<TableStatsRecord> read) {
  TableClassification result{.table = {.record = std::move(record)}};
  auto &table = result.table;
  if (read) {
    table.mode = read->journal ? TableMode::kJournaled : TableMode::kScanned;
    table.stats = std::move(*read);
  } else if (read.error().code() == StatusCode::kDataCorruption) {
    result.undecodable = std::move(read.error());
  } else if (read.error().code() != StorageClientCode::kChunkNotFound) {
    result.readFailed = std::move(read.error());
    if (previous) {
      table.mode = previous->mode;
      table.stats = previous->stats;
    } else {
      table.mode = TableMode::kUnknown;
    }
  }
  // Usually an older maintenance program wrote the statistics back. Falling back to scans is safe.
  result.journalLost = previous && previous->mode == TableMode::kJournaled && table.mode != TableMode::kJournaled;
  return result;
}

// Discovers the tables every kCatalogRefreshInterval, and when the allowlist changes, and reads their statistics
// records. A stale result only delays work: retiring and deleting rest on evidence, not on the table's mode or record.
class TableDirectory {
 public:
  // `activity` forgets the tables no longer maintained.
  TableDirectory(const std::atomic<bool> &stop, TableActivity &activity)
      : stop_(stop),
        activity_(activity) {}

  // Null before the first discovery. A failed discovery keeps the last result; loops schedule only a result of the
  // current allowlist (DiscoveredTables::requested), so a failed allowlist change runs no table of the previous one.
  std::shared_ptr<const DiscoveredTables> tables() const { return *tables_.rlock(); }
  // Deleted and purged tables from the same discovery, for the Purge loop.
  std::shared_ptr<const DiscoveredTables> purgableTables() const { return *purgable_.rlock(); }

  CoTask<void> run(internal::Runtime &runtime) {
    auto nextDiscovery = SteadyClock::time_point::min();
    std::vector<std::string> requested;
    folly::F14FastMap<Uuid, MaintainedTable> known;  // A failed statistics read keeps the last known mode and record.
    while (!stop_.load(std::memory_order_relaxed)) {
      const auto config = runtime.maintenanceConfig().clone();
      if (SteadyClock::now() < nextDiscovery && requested == config.tables()) {
        co_await folly::coro::sleep(kScheduleInterval);
        continue;
      }
      requested = config.tables();
      const auto discoveredAt = SteadyClock::now();
      auto discovered = co_await discoverTables(runtime, config, stop_);
      if (!discovered) {
        recordMaintenanceIssue(Uuid{}, "catalog", discovered.error());
        XLOGF(ERR, "Maintenance Catalog discovery failed: {}", discovered.error());
        nextDiscovery = SteadyClock::now() + kRetryInterval;
        continue;
      }
      for (const auto &record : *discovered) recordTableInfo(record.id, record.name);
      auto purgable = std::make_shared<DiscoveredTables>();
      purgable->discoveredAt = discoveredAt;
      purgable->requested = requested;
      // Archived and deleted tables are not maintained by active loops; deleted and purged tables feed Purge.
      // Tables with unsupported incompat features are skipped by both active maintenance and Purge.
      std::erase_if(*discovered, [&](TableRecord &record) {
        if (auto readable = record.features.checkReadable(record.name); readable.hasError()) {
          recordMaintenanceIssue(record.id, "catalog", readable.error());
          XLOGF(ERR, "Skipping table {} ({}): {}", record.name, record.id, readable.error());
          return true;
        }
        if (record.lifecycle.state == TableState::kDeleted || record.lifecycle.state == TableState::kPurged) {
          purgable->tables.push_back({.record = std::move(record)});
          return true;
        }
        return !isActive(record);
      });
      auto stats = co_await readStats(runtime, *discovered);
      auto next = std::make_shared<DiscoveredTables>();
      next->discoveredAt = discoveredAt;
      next->requested = requested;
      folly::F14FastMap<Uuid, MaintainedTable> classified;
      folly::F14FastSet<Uuid> maintained;
      for (size_t i = 0; i < discovered->size(); ++i) {
        auto &record = (*discovered)[i];
        const auto previous = known.find(record.id);
        if (previous != known.end() && previous->second.record.maxValueSize != record.maxValueSize) {
          XLOGF(INFO,
                "Table {} max_value_size {} -> {}",
                record.name,
                previous->second.record.maxValueSize,
                record.maxValueSize);
        }
        if (previous != known.end() && effectiveMaxKeyLen(previous->second.record) != effectiveMaxKeyLen(record)) {
          XLOGF(INFO,
                "Table {} max_key_len {} -> {}",
                record.name,
                effectiveMaxKeyLen(previous->second.record),
                effectiveMaxKeyLen(record));
        }
        auto classification = classifyTable(std::move(record),
                                            previous == known.end() ? nullptr : &previous->second,
                                            std::move(stats[i]));
        report(classification);
        const auto id = classification.table.record.id;
        next->tables.push_back(classification.table);
        classified.emplace(id, std::move(classification.table));
        maintained.insert(id);
      }
      known = std::move(classified);
      activity_.retain(maintained);
      *tables_.wlock() = std::move(next);
      *purgable_.wlock() = std::move(purgable);
      nextDiscovery = SteadyClock::now() + kCatalogRefreshInterval;
    }
  }

 private:
  // Reads every table's statistics record, kCatalogConcurrency at a time; each read's deadline starts when the window
  // admits it.
  static CoTask<std::vector<Result<TableStatsRecord>>> readStats(internal::Runtime &runtime,
                                                                 const std::vector<TableRecord> &tables) {
    TableCatalog catalog(runtime.client().keyStore());
    const auto readOne = [&](Uuid id) -> CoTryTask<TableStatsRecord> {
      co_return co_await catalog.readStats(id, Client::makeUserInfo(), catalogDeadline());
    };
    std::vector<CoTryTask<TableStatsRecord>> reads;
    reads.reserve(tables.size());
    for (const auto &table : tables) reads.push_back(readOne(table.id));
    co_return co_await folly::coro::collectAllWindowed(std::move(reads), kCatalogConcurrency);
  }

  static void report(const TableClassification &classification) {
    const auto &table = classification.table.record;
    if (classification.undecodable) recordMaintenanceIssue(table.id, "stats", *classification.undecodable);
    if (classification.readFailed) recordMaintenanceIssue(table.id, "catalog", *classification.readFailed);
    if (classification.journalLost) {
      recordMaintenanceIssue(table.id, "stats", Status(StatusCode::kDataCorruption, "Stats journal disappeared"));
      XLOGF(WARN, "Table {} lost its stats journal; maintaining it by scans and Candidate checks", table.name);
    }
  }

  const std::atomic<bool> &stop_;
  TableActivity &activity_;
  folly::Synchronized<std::shared_ptr<const DiscoveredTables>> tables_;
  folly::Synchronized<std::shared_ptr<const DiscoveredTables>> purgable_;
};

}  // namespace hf3fs::blob_kv::maintenance
