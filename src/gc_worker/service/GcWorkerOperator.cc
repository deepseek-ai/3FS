#include "GcWorkerOperator.h"

#include <folly/functional/Partial.h>
#include <folly/logging/xlog.h>

#include "GcScanner.h"
#include "GcWorkerServer.h"
#include "common/monitor/Recorder.h"
#include "common/utils/SemaphoreGuard.h"

namespace hf3fs::gc_worker::server {
namespace {
monitor::ValueRecorder gcChainGcDuration{"gc_worker.chain_gc_duration", std::nullopt, /*resetWhenCollect=*/false};
monitor::OperationRecorder gcDumpBlobChangeLog{"gc_worker.dump_blob_change_log"};
}  // namespace

GcWorkerOperator::GcWorkerOperator(GcWorkerServer &server, const GcWorkerConfig &config)
    : server_(server),
      config_(config),
      stopping_(std::make_shared<std::atomic<bool>>(false)),
      lastWorkerGcTime_(UtcTime::now()),
      lastDumpBlobChangeLogTime_(UtcTime::now()),
      backgroundRunner_(server_.tpg().bgThreadPool()),
      gcPool_(config.gc_pool(), "GcPool"),
      eventTrace_(config.event_trace_log()) {
  auto res = gcPool_.start();
  XLOGF_IF(FATAL, res.hasError(), "Failed to start GC coroutine pool: {}", res.error());
  backgroundRunner_.start("GcScan",
                          folly::partial(&GcWorkerOperator::runScanCycle, this),
                          config_.gc_scan_interval_getter());
  backgroundRunner_.start("ChainStatusReport", folly::partial(&GcWorkerOperator::reportChainGcDuration, this), [] {
    return 1_s;
  });
  backgroundRunner_.start(
      "SyncingDiskRefresh",
      [this]() -> CoTask<void> {
        syncingDiskTracker_.refresh(server_.getMgmtdClient());
        co_return;
      },
      [] { return 1_s; });
}

GcWorkerOperator::~GcWorkerOperator() = default;

auto GcWorkerOperator::stop() -> CoTask<void> {
  // Signal in-progress chain processors to abort early (after their current
  // RPC completes) before we wait for BackgroundRunner to finish.
  stopping_->store(true, std::memory_order_relaxed);
  co_await backgroundRunner_.stopAll();
  gcPool_.stopAndJoin();
}

ChainStatusPtr GcWorkerOperator::getOrCreateChainStatus(flat::ChainId chainId) {
  return chainStatusMap_.withWLock([&](auto &map) -> ChainStatusPtr {
    auto &ptr = map[chainId];
    if (!ptr) {
      ptr = std::make_shared<folly::Synchronized<GcChainSummary>>();
    }
    return ptr;
  });
}

GetDiskStatusRsp GcWorkerOperator::getDiskStatus(const GetDiskStatusReq &req) const {
  GetDiskStatusRsp rsp;

  // Step 1: Copy the disk snapshot under a short-held read lock, then filter outside the lock.
  std::vector<GcDiskStatus> disksCopy;
  diskStatusSnapshot_.withRLock([&](const auto &disks) { disksCopy = disks; });

  if (req.nodeIds.empty()) {
    rsp.disks = std::move(disksCopy);
  } else {
    robin_hood::unordered_set<flat::NodeId> filter(req.nodeIds.begin(), req.nodeIds.end());
    for (auto &d : disksCopy) {
      if (filter.count(d.nodeId)) {
        rsp.disks.push_back(std::move(d));
      }
    }
  }

  // Step 2: Merge live GC processing status into skeleton summaries.
  // Full struct copy preserves all GC status fields and automatically picks
  // up new fields added to GcChainSummary.  Identity fields (chainId,
  // isLocalHead, capacityLimit) come from the skeleton and are restored
  // after the copy so they always reflect the latest routing state.
  robin_hood::unordered_map<flat::ChainId, ChainStatusPtr> statusPtrs;
  chainStatusMap_.withRLock([&](const auto &map) { statusPtrs = map; });

  for (auto &disk : rsp.disks) {
    for (auto &summary : disk.chains) {
      auto it = statusPtrs.find(summary.chainId);
      if (it == statusPtrs.end() || !it->second) {
        continue;
      }
      it->second->withRLock([&](const auto &live) {
        auto chainId = summary.chainId;
        auto isLocalHead = summary.isLocalHead;
        auto capacityLimit = summary.capacityLimit;
        summary = live;
        summary.chainId = chainId;
        summary.isLocalHead = isLocalHead;
        summary.capacityLimit = capacityLimit;
      });
    }
  }

  return rsp;
}

void GcWorkerOperator::updateDiskStatus(std::vector<GcDiskStatus> disks) {
  diskStatusSnapshot_.withWLock([&](auto &snapshot) { snapshot = std::move(disks); });
}

bool GcWorkerOperator::tryMarkInProgress(flat::ChainId chainId) {
  return inProgressChains_.withWLock([&](auto &set) { return set.insert(chainId).second; });
}

void GcWorkerOperator::clearInProgress(flat::ChainId chainId) {
  inProgressChains_.withWLock([&](auto &set) { set.erase(chainId); });
}

// ---------------------------------------------------------------------------
// Background scan cycle
// ---------------------------------------------------------------------------

CoTask<void> GcWorkerOperator::runScanCycle() {
  if (!config_.enable_gc()) {
    co_return;
  }

  // Use the same accepted table snapshot as KvCache reads/writes and unknown-table scans.
  std::vector<String> tables;
  robin_hood::unordered_map<flat::ChainTableId, std::vector<String>> chainTableToTables;
  auto tableConfigs = server_.getKvCacheClient()->getEffectiveConfig();
  if (!tableConfigs) {
    XLOG(WARN, "Skipping GC scan: KvCache effective table snapshot is not initialized");
    co_return;
  }
  for (const auto &[name, tc] : tableConfigs->tables) {
    tables.push_back(name);
    if (tc->cr_chain_table_id != flat::ChainTableId(0)) {
      chainTableToTables[tc->cr_chain_table_id].push_back(name);
    }
  }

  // Keep previously discovered names available for metric cleanup even after a
  // table disappears or its chain is removed from the current routing snapshot.
  robin_hood::unordered_map<flat::ChainId, ChainStatusPtr> statusPtrs;
  chainStatusMap_.withRLock([&](const auto &map) { statusPtrs = map; });
  robin_hood::unordered_map<flat::ChainId, std::vector<String>> previousTablesByChain;
  for (const auto &[chainId, status] : statusPtrs) {
    if (!status) continue;
    auto &previousTables = previousTablesByChain[chainId];
    status->withRLock([&](const auto &summary) {
      for (const auto &ts : summary.tableStats) {
        previousTables.push_back(ts.table);
      }
    });
  }

  auto lastWorkerGcTime = lastWorkerGcTime_;
  auto currentWorkerGcTime = UtcTime::now();
  lastWorkerGcTime_ = currentWorkerGcTime;

  GcScanner scanner(config_,
                    GcScanner::Dependencies{
                        .mgmtdClient = server_.getMgmtdClient(),
                        .storageClient = server_.getStorageClient(),
                        .kvCacheClient = server_.getKvCacheClient(),
                        .tables = std::move(tables),
                        .chainTableToTables = std::move(chainTableToTables),
                        .nodeId = server_.appInfo().nodeId,
                        .hostname = server_.appInfo().hostname,
                        .syncingDiskTracker = &syncingDiskTracker_,
                        .previousTablesByChain = std::move(previousTablesByChain),
                    },
                    gcPool_,
                    stopping_,
                    lastWorkerGcTime,
                    currentWorkerGcTime,
                    GcScanner::Callbacks{
                        .traceLogCb = [this](const GcWorkerEventTrace &trace) { appendTraceLog(trace); },
                        .getChainStatus = [this](flat::ChainId chainId) { return getOrCreateChainStatus(chainId); },
                        .tryMarkInProgress = [this](flat::ChainId chainId) { return tryMarkInProgress(chainId); },
                        .clearInProgress = [this](flat::ChainId chainId) { clearInProgress(chainId); },
                        .diskStatusCb = [this](std::vector<GcDiskStatus> disks) { updateDiskStatus(std::move(disks)); },
                        .processBlobChangeLog =
                            [this](std::vector<std::shared_ptr<std::vector<BlobChangeLog>>> logs) {
                              processBlobChangeLog(std::move(logs));
                            }});

  if (stopping_->load(std::memory_order_relaxed)) {
    co_return;
  }
  co_await scanner.scan();
}

CoTask<void> GcWorkerOperator::reportChainGcDuration() {
  auto now = UtcClock::now();

  // Snapshot the chain status pointers under a short-held read lock.
  robin_hood::unordered_map<flat::ChainId, ChainStatusPtr> statusPtrs;
  chainStatusMap_.withRLock([&](const auto &map) { statusPtrs = map; });

  for (const auto &[chainId, statusPtr] : statusPtrs) {
    if (!statusPtr) {
      continue;
    }
    auto chainStr = fmt::to_string(uint32_t(chainId));
    auto tagSet = monitor::TagSet{{monitor::TagKey::kInstance, chainStr}};

    statusPtr->withRLock([&](const auto &summary) {
      if (summary.state == gc_worker::GcChainState::IDLE) {
        gcChainGcDuration.set(0, tagSet);
      } else {
        auto elapsed = (now > summary.scanStartTime) ? (now - summary.scanStartTime) : Duration{};
        gcChainGcDuration.set(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), tagSet);
      }
    });
  }
  co_return;
}

bool GcWorkerOperator::dumpBlobChangeLog(const Path &filePath,
                                         const std::vector<std::shared_ptr<std::vector<BlobChangeLog>>> &logs) {
  auto openRes = analytics::SerdeObjectWriter<BlobChangeLog>::open(filePath);
  if (!openRes) return false;

  auto serdeWriter = std::move(*openRes);
  uint64_t cnt = 0;

  for (const auto &logVecPtr : logs) {
    for (const auto &log : *logVecPtr) {
      serdeWriter << log;
      cnt += 1;
      if (cnt > (1 << 20)) {
        cnt = 0;
        serdeWriter.endRowGroup();
      }
      if (!serdeWriter) break;
    }
  }

  serdeWriter.endRowGroup();

  return serdeWriter.ok();
}

void GcWorkerOperator::processBlobChangeLog(std::vector<std::shared_ptr<std::vector<BlobChangeLog>>> logs) {
  if (config_.blob_change_log_dir_path().empty()) return;

  std::vector<std::shared_ptr<std::vector<BlobChangeLog>>> dumpLogs;
  auto currentTime = UtcTime::now();
  UtcTime lastDumpBlobChangeLogTime;
  blobChangeLogBuffer_.withWLock([&](auto &buffer) {
    // insert into buffer
    buffer.insert(buffer.end(), std::make_move_iterator(logs.begin()), std::make_move_iterator(logs.end()));

    // check if it reaches capacity or reaches time
    uint64_t entry_num = 0;
    for (const auto &vec : buffer) {
      entry_num += vec->size();
    }
    if (entry_num >= config_.blob_change_log_buffer_capacity() ||
        currentTime - lastDumpBlobChangeLogTime_ > config_.blob_change_log_time_interval()) {
      dumpLogs = std::move(buffer);
      lastDumpBlobChangeLogTime = lastDumpBlobChangeLogTime_;
      lastDumpBlobChangeLogTime_ = currentTime;
    }
  });

  // write to parquet
  if (!dumpLogs.empty()) {
    auto dir_path = config_.blob_change_log_dir_path();
    if (dir_path.empty()) {
      return;
    }
    auto path = Path(dir_path) / fmt::format("{:%Y-%m-%d}", currentTime) /
                fmt::format("{}-GC-{:%Y%m%d-%H%M%S}--{:%Y%m%d-%H%M%S}.parquet",
                            server_.appInfo().hostname,
                            lastDumpBlobChangeLogTime,
                            currentTime);
    boost::system::error_code ec;
    boost::filesystem::create_directories(path.parent_path(), ec);
    if (UNLIKELY(ec.failed())) {
      XLOGF(WARN,
            "GcWorkerOperator: failed to create directories for blob change log at {}, error: {}",
            path.parent_path(),
            ec.message());
    }
    backgroundRunner_.startOnce("BlobChangeLogDump",
                                [this, dumpLogs = std::move(dumpLogs), path = std::move(path)]() -> CoTask<void> {
                                  SemaphoreGuard guard(blobChangeLogDump_);
                                  co_await guard.coWait();
                                  auto recordGuard = gcDumpBlobChangeLog.record();
                                  bool ok = dumpBlobChangeLog(path, dumpLogs);
                                  if (ok) {
                                    recordGuard.succ();
                                  } else {
                                    XLOGF(WARN, "GcWorkerOperator: blob change log write to {} failed", path);
                                  }
                                  co_return;
                                });
  }
}

}  // namespace hf3fs::gc_worker::server
