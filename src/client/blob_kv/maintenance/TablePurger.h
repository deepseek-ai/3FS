#pragma once

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/maintenance/MaintenanceLoop.h"

namespace hf3fs::blob_kv::maintenance {

// Automatic physical reclamation and Catalog removal of expired deleted tables (`kDeleted` with `now >= expireAtUs`)
// and already-purged tables (`kPurged`), in bounded steps: marks `kPurged` first (blocking undelete), removes HDD
// Blobs across all chain table versions, removes SSD Pending/Meta/Candidate records, verifies zero records remain, and
// removes the Catalog entry to release the table name.
class TablePurger final : public TableMaintainer {
 public:
  using TableMaintainer::TableMaintainer;

  void refresh(const MaintainedTable &table) override {
    staleDiscovery_ = false;
    markedPurged_ = table.record.lifecycle.state == TableState::kPurged;
  }

  // Wait before re-sweeping when post-delete verification still sees records.
  Duration roundInterval(const ServiceConfig &config) const override { return config.purge().interval(); }

  bool shouldRunStep(const MaintainedTable &table, const ServiceConfig &config) const override {
    if (config.purge().interval() == 0_s || removed_ || staleDiscovery_ || !cleanup_.hasReadyRange()) {
      return false;
    }
    return markedPurged_ || shouldPurgeTable(table.record, UtcTime::now());
  }

  CoTryTask<RoundProgress> runStep(const MaintainedTable &table,
                                   const ServiceConfig &,
                                   const TableScanOptions &scan) override {
    const auto &record = table.record;
    // Validate placement before marking purged or deleting: another cluster or chain table would look empty.
    auto layout = tableLayout(table);
    if (!layout) {
      recordMaintenanceIssue(record.id, kPurgeWork, layout.error());
      co_return makeError(std::move(layout.error()));
    }
    if (deps_.stop.load(std::memory_order_relaxed)) {
      co_return makeError(StatusCode::kInterrupted);
    }

    const auto user = Client::makeUserInfo();
    TableCatalog catalog(deps_.runtime.client().keyStore());
    if (!markedPurged_) {
      auto purged = co_await catalog.markPurged(record.name, record.id, user, catalogDeadline());
      if (!purged) {
        const auto code = purged.error().code();
        if (code == StorageClientCode::kChunkNotFound || code == StatusCode::kInvalidArg) {
          if (code == StorageClientCode::kChunkNotFound) {
            removed_ = true;
          }
          staleDiscovery_ = true;
          cleanup_ = {};
          XLOGF(INFO, "Purge table={} uuid={} skipped: {}", record.name, record.id, purged.error());
          co_return RoundProgress::kFinished;
        }
        recordMaintenanceIssue(record.id, kPurgeWork, purged.error());
        co_return makeError(std::move(purged.error()));
      }
      markedPurged_ = true;
    }

    auto done = co_await deps_.runtime.client().cleanupTable(record.id, *layout, scan, deps_.stop, cleanup_);
    CO_RETURN_ON_ERROR(done);
    if (!*done) {
      co_return RoundProgress::kInProgress;
    }

    if (cleanup_.remainingHddBlobs != 0 || cleanup_.remainingSsdChunks != 0) {
      hddBlobsRemoved_ += cleanup_.hddBlobsRemoved;
      ssdChunksRemoved_ += cleanup_.ssdChunksRemoved;
      XLOGF(WARN,
            "Purge table={} uuid={} incomplete; remaining hdd_blobs={} ssd_records={}",
            record.name,
            record.id,
            cleanup_.remainingHddBlobs,
            cleanup_.remainingSsdChunks);
      recordMaintenanceIssue(record.id,
                             kPurgeWork,
                             Status(StatusCode::kIOError, "Purged table still has remaining data"));
      cleanup_ = {};
      co_return RoundProgress::kFinished;
    }

    if (deps_.stop.load(std::memory_order_relaxed)) {
      co_return makeError(StatusCode::kInterrupted);
    }
    deps_.journal.discard(record.id);
    const uint64_t totalHddRemoved = hddBlobsRemoved_ + cleanup_.hddBlobsRemoved;
    const uint64_t totalSsdRemoved = ssdChunksRemoved_ + cleanup_.ssdChunksRemoved;
    auto removed =
        co_await catalog.removePurged(record.name,
                                      record.id,
                                      {.hddBlobsRemoved = totalHddRemoved, .ssdRecordsRemoved = totalSsdRemoved},
                                      user,
                                      catalogDeadline());
    if (!removed && removed.error().code() != StorageClientCode::kChunkNotFound) {
      recordMaintenanceIssue(record.id, kPurgeWork, removed.error());
      if (removed.error().code() == StatusCode::kInvalidArg) {
        staleDiscovery_ = true;
        markedPurged_ = false;
        cleanup_ = {};
        XLOGF(WARN, "Purge table={} uuid={} did not remove Catalog entry: {}", record.name, record.id, removed.error());
        co_return RoundProgress::kFinished;
      }
      co_return makeError(std::move(removed.error()));
    }
    XLOGF(INFO,
          "Purge table={} uuid={} hdd_blobs_removed={} ssd_records_removed={}",
          record.name,
          record.id,
          totalHddRemoved,
          totalSsdRemoved);
    removed_ = true;
    cleanup_ = {};
    co_return RoundProgress::kFinished;
  }

 private:
  bool markedPurged_ = false;
  bool removed_ = false;
  bool staleDiscovery_ = false;
  uint64_t hddBlobsRemoved_ = 0;
  uint64_t ssdChunksRemoved_ = 0;
  TableCleanup cleanup_;
};

}  // namespace hf3fs::blob_kv::maintenance
