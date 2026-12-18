#include "GcScanner.h"

#include <folly/experimental/coro/Baton.h>
#include <folly/logging/xlog.h>

#include "GcChainLocator.h"
#include "GcChainProcessor.h"
#include "common/monitor/Recorder.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::gc_worker::server {
namespace {
monitor::ValueRecorder gcScanChainCount{"gc_worker.scan.chain_count"};
monitor::ValueRecorder gcTableUsedSize{"gc_worker.table_used_size", std::nullopt, /*resetWhenCollect=*/false};

/// Standalone coroutine for processing a single chain.
CoTask<void> processChainTask(kvcache::KvCacheClient *kvCacheClient,
                              std::shared_ptr<std::vector<String>> tables,
                              flat::ChainId chainId,
                              uint64_t capacityLimit,
                              std::shared_ptr<const GcChainLocator> locator,
                              const GcWorkerConfig &config,
                              GcContext ctx,
                              std::function<void(flat::ChainId)> clearFn,
                              std::shared_ptr<std::atomic<uint64_t>> processedChains,
                              std::shared_ptr<std::atomic<uint64_t>> failedChains,
                              std::shared_ptr<std::atomic<uint64_t>> pendingTasks,
                              std::shared_ptr<folly::coro::Baton> doneBaton) {
  try {
    GcChainProcessor processor(*kvCacheClient, *tables, *locator, config, std::move(ctx));
    co_await processor.processChain(chainId, capacityLimit);
    (*processedChains)++;
  } catch (const std::exception &e) {
    XLOGF(ERR, "GcWorker: unexpected error processing chain {}: {}", chainId, e.what());
    (*failedChains)++;
  }

  clearFn(chainId);

  if (pendingTasks->fetch_sub(1) == 1) {
    doneBaton->post();
  }
}

}  // namespace

CoTask<void> GcScanner::scan() {
  XLOGF(INFO, "GcWorker: starting GC scan on node {} (hostname: {})", deps_.nodeId, deps_.hostname);

  if (stopping_ && stopping_->load(std::memory_order_relaxed)) {
    co_return;
  }

  auto routingInfo = deps_.mgmtdClient->getRoutingInfo()->raw();
  if (!routingInfo) {
    XLOGF(ERR, "GcWorker: failed to get routing info, will retry next round");
    co_return;
  }

  auto locator = std::make_shared<const GcChainLocator>(deps_.mgmtdClient,
                                                        deps_.hostname,
                                                        deps_.chainTableToTables,
                                                        deps_.syncingDiskTracker);

  // Build reverse map: ChainId → ChainTableId for table filtering per chain.
  auto chainToTableMap = locator->buildChainToTableMap(*routingInfo);

  auto localChains = locator->getLocalHeadChains(*routingInfo);
  robin_hood::unordered_set<flat::ChainId> localHeadChainSet(localChains.begin(), localChains.end());
  gcScanChainCount.set(localChains.size());
  XLOGF(INFO, "GcWorker: found {} chains with head target on this machine", localChains.size());

  // computeCapacityLimits now returns fully-populated GcDiskStatus objects
  // with skeleton GcChainSummary entries (chainId, isLocalHead, capacityLimit).
  auto diskStatuses = co_await locator->computeCapacityLimits(*routingInfo,
                                                              *deps_.storageClient,
                                                              localHeadChainSet,
                                                              chainToTableMap,
                                                              config_.chain_table_capacity_ratio(),
                                                              config_.disk_capacity_override());

  if (stopping_ && stopping_->load(std::memory_order_relaxed)) {
    co_return;
  }

  // Publish an initial disk status snapshot immediately so that getDiskStatus
  // returns meaningful data while chain tasks are still running.
  if (cb_.diskStatusCb) {
    cb_.diskStatusCb(diskStatuses);
  }

  // Group local-head chains by disk for fair interleaving, reading capacity
  // directly from the GcChainSummary entries in diskStatuses.
  //
  // A chain whose targets are spread over several local disks appears once per
  // disk in diskStatuses.  Schedule each chain only once: GC works per chain,
  // and scheduling the extra entries always trips tryMarkInProgress, wasting a
  // pool slot and counting as skipped.
  struct ChainTask {
    flat::ChainId chainId;
    uint64_t capacityLimit;
  };
  std::vector<std::vector<ChainTask>> chainsByDisk;
  robin_hood::unordered_set<flat::ChainId> scheduledChains;
  for (const auto &ds : diskStatuses) {
    std::vector<ChainTask> diskChains;
    for (const auto &summary : ds.chains) {
      if (summary.isLocalHead && scheduledChains.insert(summary.chainId).second) {
        diskChains.push_back(ChainTask{summary.chainId, summary.capacityLimit});
      }
    }
    if (!diskChains.empty()) {
      chainsByDisk.push_back(std::move(diskChains));
    }
  }

  // Round-robin interleave chains across disks.
  std::vector<ChainTask> interleavedChains;
  {
    size_t maxChainsPerDisk = 0;
    for (const auto &dc : chainsByDisk) {
      maxChainsPerDisk = std::max(maxChainsPerDisk, dc.size());
    }
    interleavedChains.reserve(localChains.size());
    for (size_t slot = 0; slot < maxChainsPerDisk; slot++) {
      for (const auto &dc : chainsByDisk) {
        if (slot < dc.size()) {
          interleavedChains.push_back(dc[slot]);
        }
      }
    }
  }

  // Shared counters across concurrent chain tasks.
  auto processedChains = std::make_shared<std::atomic<uint64_t>>(0);
  auto failedChains = std::make_shared<std::atomic<uint64_t>>(0);
  auto pendingTasks = std::make_shared<std::atomic<uint64_t>>(0);
  auto doneBaton = std::make_shared<folly::coro::Baton>();

  uint64_t enqueuedCount = 0;
  uint64_t skippedChains = 0;
  std::vector<ChainStatusPtr> enqueuedChainStatuses;

  // Pre-build shared_ptr<vector<String>> per chain table ID so the hot loop
  // below reuses the same allocation for all chains in the same table.
  auto noConfiguredTables = std::make_shared<std::vector<String>>();
  robin_hood::unordered_map<flat::ChainTableId, std::shared_ptr<std::vector<String>>> tablesPtrCache;
  for (const auto &[ctId, tableNames] : deps_.chainTableToTables) {
    tablesPtrCache[ctId] = std::make_shared<std::vector<String>>(tableNames);
  }

  std::vector<std::shared_ptr<std::vector<BlobChangeLog>>> blobChangeLogs;

  for (const auto &ct : interleavedChains) {
    // Abort enqueuing new tasks if stop has been requested.
    if (stopping_ && stopping_->load(std::memory_order_relaxed)) {
      skippedChains++;
      continue;
    }

    // Skip chains that are still being processed from a previous scan cycle.
    if (!cb_.tryMarkInProgress(ct.chainId)) {
      skippedChains++;
      continue;
    }

    (*pendingTasks)++;
    enqueuedCount++;

    // Determine which tables to scan for this chain based on its chain table ID.
    // Unconfigured chains still run the processor's unknown-table scan.
    std::shared_ptr<std::vector<String>> chainTables = noConfiguredTables;
    if (!tablesPtrCache.empty()) {
      auto ctIt = chainToTableMap.find(ct.chainId);
      if (ctIt != chainToTableMap.end()) {
        auto cacheIt = tablesPtrCache.find(ctIt->second);
        if (cacheIt != tablesPtrCache.end()) {
          chainTables = cacheIt->second;
        }
      }
    }

    // Obtain (or create) the per-chain shared status object.
    auto chainStatus = cb_.getChainStatus(ct.chainId);
    enqueuedChainStatuses.push_back(chainStatus);

    // Leave the sink absent when logging is disabled so processors do not
    // retain a second copy of every newly added or evicted blob's key.
    std::shared_ptr<std::vector<BlobChangeLog>> blobChangeLog;
    if (!config_.blob_change_log_dir_path().empty()) {
      blobChangeLog = std::make_shared<std::vector<BlobChangeLog>>();
      blobChangeLogs.push_back(blobChangeLog);
    }

    auto task = processChainTask(deps_.kvCacheClient.get(),
                                 std::move(chainTables),
                                 ct.chainId,
                                 ct.capacityLimit,
                                 locator,
                                 config_,
                                 GcContext{.nodeId = deps_.nodeId,
                                           .traceLogCb = cb_.traceLogCb,
                                           .chainStatus = std::move(chainStatus),
                                           .stopping = stopping_,
                                           .lastWorkerGcTime = lastWorkerGcTime_,
                                           .currentWorkerGcTime = currentWorkerGcTime_,
                                           .blobChangeLog = blobChangeLog},
                                 cb_.clearInProgress,
                                 processedChains,
                                 failedChains,
                                 pendingTasks,
                                 doneBaton);

    // Apply backpressure instead of dropping the chain when the bounded pool
    // queue is full: wait for a free slot so that every local-head chain is
    // dispatched exactly once per scan cycle.  The wait is cancellation-aware,
    // so shutdown still unwinds promptly.
    co_await pool_.coEnqueue(std::move(task));
  }

  // Wait for all enqueued tasks to complete.
  if (enqueuedCount > 0) {
    co_await *doneBaton;
  }

  // Report per-table used capacity aggregated across all processed head chains.
  // Each table tag gets the sum of totalSize from all chains that have blobs in
  // that table.  Tables not seen in any chain are set to 0 so that monitoring
  // reflects the drop when all blobs of a table are evicted or the chain moves away.
  {
    robin_hood::unordered_map<std::string, int64_t> tableUsedSize;
    // Unknown tables and removed chains must also overwrite their previous metric values.
    for (const auto &[_, previousTables] : deps_.previousTablesByChain) {
      for (const auto &table : previousTables) {
        tableUsedSize[table] = 0;
      }
    }
    // Initialize all configured tables to 0 so that tables with no blobs still
    // get reported (and former non-zero values are overwritten to 0).
    for (const auto &table : deps_.tables) {
      tableUsedSize[table] = 0;
    }
    for (const auto &tableMapping : config_.virtual_table_mappings()) {
      if (!tableMapping.virtual_table_name().empty()) {
        tableUsedSize[tableMapping.virtual_table_name()] = 0;
      }
    }
    for (const auto &chainStatus : enqueuedChainStatuses) {
      if (!chainStatus) {
        continue;
      }
      chainStatus->withRLock([&](const auto &summary) {
        for (const auto &ts : summary.tableStats) {
          tableUsedSize[ts.table] += static_cast<int64_t>(ts.totalSize);
        }
      });
    }
    for (const auto &[table, size] : tableUsedSize) {
      gcTableUsedSize.set(size, monitor::TagSet{{monitor::TagKey::kTag, table}});
    }
  }

  // Clear metrics for chains that were previously processed but are no longer
  // head targets on this node.  This zeroes the persistent oldest_access_time
  // ValueRecorder so monitoring reflects the drop immediately.
  auto tablesToClear = deps_.tables;
  for (const auto &tableMapping : config_.virtual_table_mappings()) {
    if (!tableMapping.virtual_table_name().empty()) {
      tablesToClear.push_back(tableMapping.virtual_table_name());
    }
  }
  for (const auto &[chainId, previousTables] : deps_.previousTablesByChain) {
    if (!localHeadChainSet.count(chainId)) {
      auto chainTablesToClear = tablesToClear;
      chainTablesToClear.insert(chainTablesToClear.end(), previousTables.begin(), previousTables.end());
      GcChainProcessor::clearMetrics(chainId, chainTablesToClear);
    }
  }

  // Publish a final disk status snapshot after all chain tasks have completed.
  if (cb_.diskStatusCb) {
    cb_.diskStatusCb(diskStatuses);
  }

  if (cb_.processBlobChangeLog) {
    cb_.processBlobChangeLog(blobChangeLogs);
  }

  XLOGF(INFO,
        "GcWorker: GC scan completed: total={}, enqueued={}, processed={}, skipped={}, failed={}",
        localChains.size(),
        enqueuedCount,
        processedChains->load(),
        skippedChains,
        failedChains->load());
}

}  // namespace hf3fs::gc_worker::server
