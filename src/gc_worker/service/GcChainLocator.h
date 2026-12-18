#pragma once

#include <map>

#include "SyncingDiskTracker.h"
#include "client/mgmtd/MgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/utils/Coroutine.h"
#include "fbs/gc_worker/SerdeService.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::gc_worker::server {

/**
 * @brief Handles chain-to-node GC ownership checks and per-target capacity computation.
 *
 * Responsible for:
 * - Finding chains whose GC owner resides on the local machine.
 *   The GC owner is determined by hashing each UPTODATE target's (targetId, nodeId)
 *   and picking the node with the highest hash, giving a uniform assignment.
 * - Checking whether a chain's GC owner is still local (for failover detection).
 * - Computing per-target capacity limits from disk space info.
 */
class GcChainLocator {
 public:
  /// @param chainTableToTables  Mapping from ChainTableId to table names.
  ///                            Preferred chain table assignments for configured-table scans.
  ///                            Discovery always includes all routed CR chains, even when empty.
  /// @param syncingDiskTracker  Optional tracker for syncing-chain disk cache.
  ///                            When provided, isTargetOnSyncingDisk() uses the cache
  ///                            for cheap O(1) lookups instead of full chain iteration.
  GcChainLocator(std::shared_ptr<::hf3fs::client::MgmtdClient> mgmtdClient,
                 const String &hostname,
                 robin_hood::unordered_map<flat::ChainTableId, std::vector<String>> chainTableToTables = {},
                 const SyncingDiskTracker *syncingDiskTracker = nullptr)
      : mgmtdClient_(std::move(mgmtdClient)),
        hostname_(hostname),
        chainTableToTables_(std::move(chainTableToTables)),
        syncingDiskTracker_(syncingDiskTracker) {}

  /**
   * @brief Gets chain IDs whose GC owner resides on the same machine as this GC worker.
   * The GC owner is selected by hashing (targetId, nodeId) across all UPTODATE targets
   * and picking the node with the highest hash.
   * @param routingInfo Routing information containing chain/target/node mappings
   * @return Vector of chain IDs owned by this node for GC
   */
  std::vector<flat::ChainId> getLocalHeadChains(const flat::RoutingInfo &routingInfo) const;

  /**
   * @brief Checks whether the GC owner of a chain is still on this machine.
   * Fetches a fresh routing info snapshot from mgmtd.
   * Used to detect ownership change mid-scan and abort processing the chain.
   * @param chainId The chain to check
   * @return true if GC owner is still local, false otherwise
   */
  bool isGcOwnerLocal(flat::ChainId chainId) const;

  /**
   * @brief Queries disk space info from local storage nodes and computes per-chain
   * capacity limits, returning fully populated GcDiskStatus objects.
   *
   * Each GcDiskStatus contains skeleton GcChainSummary entries with chainId,
   * isLocalHead, and capacityLimit already filled in.  The GcScanner later
   * associates each chain's live ChainStatusPtr with these entries.
   *
   * Capacity formula per target: disk_capacity * table_ratio / num_targets * k * R / (k + m)
   * where table_ratio comes from chainTableCapacityRatio (or equal division if empty).
   *
   * @param routingInfo Routing information for finding local storage nodes
   * @param storageClient Storage client for querying space info
   * @param localHeadChainSet Set of chain IDs owned by this GC worker
   * @param chainToTable Reverse map from ChainId to ChainTableId (from buildChainToTableMap)
   * @param chainTableCapacityRatio Optional per-chain-table disk capacity ratios
   * @param diskCapacityOverride Optional fixed disk capacity in bytes used for per-target
   *        capacity calculation across all disks; 0 uses each disk's reported capacity.
   *        Exceeding the reported capacity logs DFATAL and uses it in release builds.
   * @return Vector of GcDiskStatus, one per disk on local storage nodes
   */
  CoTask<std::vector<gc_worker::GcDiskStatus>> computeCapacityLimits(
      const flat::RoutingInfo &routingInfo,
      storage::client::StorageClient &storageClient,
      const robin_hood::unordered_set<flat::ChainId> &localHeadChainSet,
      const robin_hood::unordered_map<flat::ChainId, flat::ChainTableId> &chainToTable,
      const std::map<std::string, double> &chainTableCapacityRatio = {},
      uint64_t diskCapacityOverride = 0) const;

  /**
   * @brief Returns the TargetIds of all SERVING targets for a chain.
   * The head target is at index 0. Used by Phase 2 to query non-head targets.
   * Note: LASTSRV targets are excluded — they are being drained and should not
   * be queried for access timestamps.
   */
  std::vector<flat::TargetId> getServingTargetIds(flat::ChainId chainId) const;

  /**
   * @brief Checks whether a target is on a disk that hosts any target of a
   * chain currently in SYNCING state.  Uses the SyncingDiskTracker cache for
   * cheap O(1) lookups; falls back to full chain iteration if no tracker is
   * provided.
   * @return true if the target's disk has at least one syncing chain
   */
  bool isTargetOnSyncingDisk(flat::TargetId targetId) const;

  /// Build a reverse map from all routing chain tables, including historical versions.
  /// Configured chain tables take precedence, preserving configured-table scan assignments.
  /// Chains without a chain table remain eligible for discovery and default capacity allocation.
  robin_hood::unordered_map<flat::ChainId, flat::ChainTableId> buildChainToTableMap(
      const flat::RoutingInfo &routingInfo) const;

 private:
  /**
   * @brief Collects NodeIds of local storage nodes matching our hostname.
   */
  std::vector<flat::NodeId> getLocalStorageNodeIds(const flat::RoutingInfo &routingInfo) const;

  /// Build the set of all routed chains except EC chains identified by crEcMappings.
  robin_hood::unordered_set<flat::ChainId> buildGcChainSet(const flat::RoutingInfo &routingInfo) const;

  std::shared_ptr<::hf3fs::client::MgmtdClient> mgmtdClient_;
  const String hostname_;
  robin_hood::unordered_map<flat::ChainTableId, std::vector<String>> chainTableToTables_;
  const SyncingDiskTracker *syncingDiskTracker_ = nullptr;
};

}  // namespace hf3fs::gc_worker::server
