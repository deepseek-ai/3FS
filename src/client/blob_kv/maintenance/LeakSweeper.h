#pragma once

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/maintenance/LeakSweep.h"
#include "client/blob_kv/maintenance/MaintenanceLoop.h"

namespace hf3fs::blob_kv::maintenance {

// Leak sweeps of the tables counted by the stats journal: HDD inventory with reconciliation, in steps, resuming from
// and saving to the table's Catalog progress record (LeakSweep.h). A round is one sweep.
class LeakSweeper final : public TableMaintainer {
 public:
  using TableMaintainer::TableMaintainer;

  // The wait between sweeps is in the progress record (shouldSweepLeaks).
  Duration roundInterval(const ServiceConfig &) const override { return 0_s; }

  bool shouldRunStep(const MaintainedTable &table, const ServiceConfig &config) const override {
    const auto *record = progress_ && progress_->record ? &*progress_->record : nullptr;
    return table.mode == TableMode::kJournaled && shouldSweepLeaks(config.leak_sweep(), record, UtcTime::now());
  }

  CoTryTask<RoundProgress> runStep(const MaintainedTable &table,
                                   const ServiceConfig &config,
                                   const TableScanOptions &scan) override {
    const auto &name = table.record.name;
    const auto id = table.record.id;
    if (!progress_) {
      // Whether a sweep is due depends on the record: read it, and let the loop decide again.
      TableCatalog catalog(deps_.runtime.client().keyStore());
      auto stored = co_await catalog.readLeakSweep(id, Client::makeUserInfo(), catalogDeadline());
      CO_RETURN_ON_ERROR(stored);
      progress_ = std::move(*stored);
      co_return RoundProgress::kInProgress;
    }
    auto layout = tableLayout(table);
    CO_RETURN_ON_ERROR(layout);
    auto record = startSweep(progress_->record, config.leak_sweep(), UtcTime::now());
    auto chains = deps_.runtime.client().chunkStore().allVersionChains(layout->chunk_chain_table_id());
    CO_RETURN_ON_ERROR(chains);
    const size_t window = 2 * size_t(scan.chainConcurrency);
    auto cursors = leakSweepCursors(record.current, *chains, window);
    const auto options = inventoryOptions(config, scan);
    const auto stepStartedAt = SteadyClock::now();
    auto result = co_await runPass(table, *layout, options, cursors);
    CO_RETURN_ON_ERROR(result);
    // The listing failure is already an issue of the inventory pass; this one counts skipped chains for leak sweeps.
    for (const auto chain : saveLeakSweepCursors(record.current, *chains, cursors, window, stepStartedAt)) {
      recordMaintenanceIssue(id, "leak_sweep", Status(StatusCode::kIOError, "Leak sweep skipped a chain"));
      XLOGF(WARN, "LeakSweep table={} skips chain {} for this sweep after a failed listing", name, chain);
    }
    absorbStep(record.current, *result);
    const bool swept = scanComplete(cursors);
    if (swept) {
      const auto sweep = record.current;
      const auto now = UtcTime::now();
      const auto next = finishSweep(record, config.leak_sweep(), now);
      const auto tookSeconds = std::max<int64_t>(0, (now.toMicroseconds() - sweep.startedAtUs) / 1'000'000);
      recordLeakSweep(id, sweep, tookSeconds, next.asUs().count() / 1'000'000);
      XLOGF(INFO,
            "LeakSweep table={} swept checked={} retired={} errors={} took={}s next_in={}",
            name,
            sweep.entries,
            sweep.retired,
            sweep.errors,
            tookSeconds,
            next);
    }
    CO_RETURN_ON_ERROR(co_await save(id, std::move(record)));
    XLOGF_IF(INFO,
             result->scanned || result->entriesRetired,
             "LeakSweep table={} scanned={} checked={} retired={} errors={}",
             name,
             result->scanned,
             result->entriesChecked,
             result->entriesRetired,
             result->errors);
    // Chunks a sweep failed to check wait for the next sweep, whose interval did not double.
    co_return swept ? RoundProgress::kFinished : RoundProgress::kInProgress;
  }

 private:
  // One inventory pass with reconciliation over the window's chains.
  CompactionOptions inventoryOptions(const ServiceConfig &config, const TableScanOptions &scan) const {
    const auto minAge = std::max(config.leak_sweep().min_age(), 1_s * deps_.runtime.config().pending_timeout_s());
    return CompactionOptions{.scan = scan,
                             .source = CompactionOptions::Source::kHddReconcile,
                             .sourceUtilizationThreshold = config.compact_utilization_percent() / 100.0,
                             .minChunkAge = minAge,
                             .windowBytes = config.compaction().window_bytes(),
                             .reclaim = false};
  }

  // Writes the record by CAS on the ETag last read or written.
  CoTryTask<void> save(Uuid table, TableLeakSweepRecord record) {
    TableCatalog catalog(deps_.runtime.client().keyStore());
    auto etag =
        co_await catalog.writeLeakSweep(table, record, progress_->etag, Client::makeUserInfo(), catalogDeadline());
    if (!etag) {
      // Another process moved the record: reread it, and rebuild the cursors from it, before the next step. Any other
      // failure, such as a record too large for a KeyStore value, repeats every step: report it.
      if (!KeyStore::isWriteConflict(etag.error())) recordMaintenanceIssue(table, "leak_sweep", etag.error());
      progress_.reset();
      co_return makeError(std::move(etag.error()));
    }
    progress_ = TableCatalog::StoredLeakSweep{.record = std::move(record), .etag = std::move(*etag)};
    co_return Void{};
  }

  // The progress record as last read or written; reloaded after a failed write.
  std::optional<TableCatalog::StoredLeakSweep> progress_;
};

}  // namespace hf3fs::blob_kv::maintenance
