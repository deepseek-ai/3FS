#pragma once

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/maintenance/MaintenanceLoop.h"

namespace hf3fs::blob_kv::maintenance {

// Statistics scans of a table, in steps, saved to its Catalog stats record once complete. When a table scans is
// shouldScanStats; a journaled table only calibrates. Every failure is a `stats` issue.
class StatsScanner final : public TableMaintainer {
 public:
  using TableMaintainer::TableMaintainer;

  void refresh(const MaintainedTable &table) override {
    // Like the Catalog, the scan that started later wins: a refresh read before this loop's own scan was saved must
    // not take it back. An equal start brings the journal's newer counts.
    if (table.stats && (!stored_ || table.stats->startedAtUs >= stored_->startedAtUs)) stored_ = table.stats;
  }

  // When a table scans is shouldScanStats, from the stored record: no wait after a scan.
  Duration roundInterval(const ServiceConfig &) const override { return 0_s; }

  bool shouldRunStep(const MaintainedTable &table, const ServiceConfig &config) const override {
    if (table.mode == TableMode::kUnknown) return false;
    const bool journaled = table.mode == TableMode::kJournaled;
    // A zero interval for this kind of table stops scans, an unfinished one included: it resumes when re-enabled.
    if ((journaled ? config.stats().calibrate_interval() : config.stats().interval()) == 0_s) return false;
    if (!scan_.ranges.empty()) return true;
    // Pendings seen since the last scan started: the scan is no snapshot, so changes consumed while it ran may be
    // missing from it. Without a Pending loop nothing is watched: every table counts as changed.
    const auto &record = table.record;
    // Inline-enabled tables write SSD values without Pendings, so they calibrate on calibrate_interval regardless of
    // Pending activity rather than sleeping until max_interval.
    const bool changed = !stored_ || config.pending().interval() == 0_s ||
                         record.features.has(TableFeatures::kInlineValues) ||
                         deps_.activity.pendingSince(record.id, UtcTime::fromMicroseconds(stored_->startedAtUs));
    return shouldScanStats(config.stats(), journaled, stored_, record.createdAtUs, changed, UtcTime::now());
  }

  CoTryTask<RoundProgress> runStep(const MaintainedTable &table,
                                   const ServiceConfig &config,
                                   const TableScanOptions &scan) override {
    auto result = co_await scanStep(table, config, scan);
    if (!result) recordMaintenanceIssue(table.record.id, "stats", result.error());
    co_return result;
  }

 private:
  // A round is one scan, finished once saved.
  CoTryTask<RoundProgress> scanStep(const MaintainedTable &table,
                                    const ServiceConfig &config,
                                    const TableScanOptions &scan) {
    auto layout = tableLayout(table);
    CO_RETURN_ON_ERROR(layout);
    const auto &record = table.record;
    if (scan_.ranges.empty()) {
      const bool large = stored_ && (stored_->stats.liveKeys > config.stats().sample_above_keys() ||
                                     stored_->stats.metaBytes > config.stats().sample_above_meta_bytes());
      scan_.sampleEvery = large ? config.stats().sample_every() : 1;
    }
    auto stats = co_await deps_.runtime.client().scanTableStats(record.id, *layout, scan, deps_.stop, scan_);
    CO_RETURN_ON_ERROR(stats);
    if (!stats->has_value()) co_return RoundProgress::kInProgress;
    TableStatsRecord snapshot{.startedAtUs = scan_.startedAtUs,
                              .completedAtUs = scan_.completedAtUs,
                              .stats = std::move(**stats),
                              .sampleEvery = scan_.sampleEvery};
    if (deps_.stop.load(std::memory_order_relaxed)) co_return makeError(StatusCode::kInterrupted);
    TableCatalog catalog(deps_.runtime.client().keyStore());
    CO_RETURN_ON_ERROR(co_await catalog.updateStats(record.id, snapshot, Client::makeUserInfo(), catalogDeadline()));
    deps_.journal.discard(record.id);                  // The scan's counts already include the held changes.
    if (stored_) snapshot.journal = stored_->journal;  // Kept by updateStats.
    XLOGF(INFO,
          "Stats table={} live_keys={} logical_bytes={} inline_keys={} inline_bytes={} hdd_blobs={} "
          "sample_every={} journaled={} took={}s",
          record.name,
          snapshot.stats.liveKeys,
          snapshot.stats.logicalBytes,
          snapshot.stats.inlineKeys,
          snapshot.stats.inlineBytes,
          snapshot.stats.hddBlobs,
          scan_.sampleEvery,
          table.mode == TableMode::kJournaled,
          (snapshot.completedAtUs - snapshot.startedAtUs) / 1'000'000);
    // updateStats keeps a record whose scan started later; then this scan was not saved, and the next refresh brings
    // the saved one.
    if (!stored_ || snapshot.startedAtUs > stored_->startedAtUs) stored_ = std::move(snapshot);
    scan_ = {};
    co_return RoundProgress::kFinished;
  }

  // The stored statistics, as last read by the directory or written by this loop: the newer scan wins.
  std::optional<TableStatsRecord> stored_;
  TableStatsScan scan_;  // The scan in progress; empty between scans.
};

}  // namespace hf3fs::blob_kv::maintenance
