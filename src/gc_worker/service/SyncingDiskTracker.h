#pragma once

#include <atomic>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <memory>

#include "client/mgmtd/MgmtdClient.h"
#include "common/utils/RobinHood.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::gc_worker::server {

/**
 * @brief Tracks which disks (nodeId, diskIndex) host targets of chains that
 * are currently in SYNCING state.
 *
 * The syncing-disk set is expensive to compute (iteration over all chains and
 * targets), so the result is cached in a folly::atomic_shared_ptr.  The cache
 * is refreshed periodically by a background task in GcWorkerOperator, and
 * consumed by GcChainLocator::isTargetOnSyncingDisk() via a cheap load()+lookup.
 *
 * Lifecycle: owned by GcWorkerOperator (server lifetime).  A pointer is passed
 * through GcScanner::Dependencies → GcChainLocator.
 */
class SyncingDiskTracker {
 public:
  // Disk key: upper 32 bits = nodeId.toUnderType(), lower 32 bits = diskIndex.
  using DiskKey = uint64_t;
  using SyncingDiskSet = robin_hood::unordered_set<DiskKey>;

  /**
   * @brief Recomputed the syncing-disk set from the latest routing info.
   * If the routing info version has not changed since the last refresh,
   * this is a no-op.
   */
  void refresh(const std::shared_ptr<::hf3fs::client::MgmtdClient> &mgmtdClient);

  /// Atomically loads a shared_ptr to the current syncing-disk set.
  /// Returns nullptr if the cache has not yet been populated.
  std::shared_ptr<const SyncingDiskSet> getSyncingDiskSet() const { return syncingDiskSet_.load(); }

 private:
  folly::atomic_shared_ptr<const SyncingDiskSet> syncingDiskSet_;
  std::atomic<uint64_t> lastRoutingVersion_{0};
};

}  // namespace hf3fs::gc_worker::server
