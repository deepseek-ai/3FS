#pragma once

#include <atomic>
#include <boost/container/deque.hpp>
#include <functional>
#include <limits>
#include <memory>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "common/utils/UtcTime.h"
#include "fbs/gc_worker/SerdeService.h"
#include "fbs/storage/Common.h"
#include "gc_worker/protocol/EventLog.h"

namespace hf3fs::gc_worker::server {

enum class UserType : uint8_t {
  UNKNOWN = 0,
  API = 1,
  WEB = 2,
  ANY = 3,
};

enum class BlobType : uint8_t {
  UNKNOWN = 0,
  STATE = 1,
  BLOCK = 2,
  ANY = 3,
};

/// Listing never populates KvBlobKey::etag; conditional removal uses the
/// metadata etag instead. Do not carry an empty optional<string> per blob.
struct GcBlobKey {
  std::string key;
  std::string root;
  uint32_t depth = 0;

  GcBlobKey() = default;
  GcBlobKey(kvcache::KvBlobKey value)
      : key(std::move(value.key)),
        root(std::move(value.root)),
        depth(value.depth) {}

  operator kvcache::KvBlobKey() const { return {key, root, depth}; }
};

/**
 * @brief Represents a blob with lightweight metadata used during GC evaluation.
 *
 * Populated from KvCacheClient::listBlobs() during Phase 1.
 * Only the fields needed for GC decision-making and conditional removal are
 * kept in memory — etag and storageType for the CAS remove, accessTimestamp
 * for LRU ordering and cross-replica merge.  The full KvCacheBlobMeta is NOT
 * retained, saving memory when millions of blobs are scanned.
 *
 * Lifecycle of timestamp fields:
 * - Phase 1 (list):  accessTimestamp is populated from the head target.
 * - Phase 2 (merge): accessTimestamp primary/secondary and accessCount are
 *                     updated to the max across all serving replicas.
 * - Phase 3 (stats/evict): access statistics use the merged metadata. evictAge
 *                     is computed from the merged accessTimestamp, with any
 *                     configured age adjustments applied only for LRU sorting.
 */
struct BlobEntry {
  static constexpr size_t kNoHotspot = std::numeric_limits<size_t>::max();

  std::string table;                                // effective table name for GC rules and stats
  std::string physicalTable;                        // physical KvCache table used for RPC operations
  GcBlobKey blobKey;                                // logical key (from listBlobs result)
  storage::ETag etag;                               // etag for CAS conditional remove
  std::vector<kvcache::KvCacheEcGroup> ecGroups{};  // per-blob EC groups; needed so the remove GcChunk
                                                    // records the correct removingGroups (empty = implicit)
  std::optional<flat::ChainId> chainId{};           // chainId for this blob (from listBlobs result)
  UtcTime createTime{};
  storage::AccessTimestamp accessTimestamp;  // raw access timestamp (merged across replicas)
  uint64_t size = 0;                         // blob data length in bytes
  int64_t evictAge = 0;                      // effective age in seconds (set in Phase 3 only)
  uint64_t depth = 0;                        // block depth
  size_t hotspotIndex = kNoHotspot;          // index in this effective table's staged hotspots, set in Phase 1
  uint32_t accessCount = 0;                  // max access count across replicas
  uint32_t priority = UINT32_MAX;            // gc priority (low=evicted first)
  // Group narrow fields to avoid per-entry alignment gaps.
  kvcache::StorageType storageType = kvcache::StorageType::CR;  // CR vs EC (determines remove path)
  UserType userType = UserType::UNKNOWN;                        // user type (from userAttrs["usertype"])
  BlobType blobType = BlobType::BLOCK;                          // type of blob (block or state)
  bool isUndefinedTable = false;  // physical table absent from KvCache config; independent of virtual-table mapping
  bool deleteCandidate = false;   // set after rule evaluation; avoids a chain-sized pointer vector
  bool removed = false;           // set only after successful conditional removal

  void mergeAccessStats(storage::AccessTimestamp otherTimestamp, uint32_t otherAccessCount) {
    accessTimestamp =
        storage::AccessTimestamp((uint64_t{std::max(accessTimestamp.primaryTs(), otherTimestamp.primaryTs())} << 32) |
                                 uint64_t{std::max(accessTimestamp.secondaryTs(), otherTimestamp.secondaryTs())});
    accessCount = std::max(accessCount, otherAccessCount);
  }

  /// Sort by evictAge ascending (youngest first); ties broken by depth ascending
  /// (shallower / root-ward blobs are retained first).
  bool operator<(const BlobEntry &rhs) const {
    if (priority != rhs.priority) {
      // entry with lower priority is evicted first
      return priority > rhs.priority;
    }
    if (evictAge != rhs.evictAge) {
      return evictAge < rhs.evictAge;
    }
    return blobKey.depth < rhs.blobKey.depth;
  }
};

/// Large fixed-size blocks avoid vector's spare capacity and full-array
/// reallocations. Limit bytes rather than element count to fit allocator size
/// classes without rounding a slightly oversized block up to the next class.
/// Random access is retained for in-place eviction sorting.
using BlobEntries = boost::container::
    deque<BlobEntry, void, boost::container::deque_options<boost::container::block_bytes<1 << 20>>::type>;

/**
 * @brief Result of the eviction phase (Phase 3).
 *
 * Field names match GcChainSummary (evictedBlobs/evictedSize/skippedBlobs)
 * so that copying the result into the summary is a direct assignment.
 */
struct EvictResult {
  uint64_t evictedBlobs = 0;
  uint64_t evictedSize = 0;
  uint64_t skippedBlobs = 0;

  /// Copy eviction results into a GcChainSummary.
  void applyTo(gc_worker::GcChainSummary &summary) const {
    summary.evictedBlobs = evictedBlobs;
    summary.evictedSize = evictedSize;
    summary.skippedBlobs = skippedBlobs;
  }
};

/**
 * @brief The log of blob changes (new blob, evicted blob)
 */
struct BlobChangeLog {
  SERDE_STRUCT_FIELD(blobKey, std::string{});
  SERDE_STRUCT_FIELD(table, std::string{});
  SERDE_STRUCT_FIELD(eventTime, UtcTime{});
  SERDE_STRUCT_FIELD(size, uint64_t{});
  SERDE_STRUCT_FIELD(priority, uint64_t{});
  SERDE_STRUCT_FIELD(accessCount, uint64_t{});
  SERDE_STRUCT_FIELD(blobType, BlobType{});
  SERDE_STRUCT_FIELD(isEviction, bool{});
};

/// Per-chain live status, shared between the GcChainProcessor (writer) and
/// getDiskStatus (reader).  Each chain has its own Synchronized instance,
/// eliminating global lock contention.
using ChainStatusPtr = std::shared_ptr<folly::Synchronized<gc_worker::GcChainSummary>>;

/**
 * @brief Bundles shared state passed into GcChainProcessor,
 * keeping the constructor signature small.
 */
struct GcContext {
  flat::NodeId nodeId;
  std::function<void(const GcWorkerEventTrace &)> traceLogCb;
  /// Live status for this chain. The processor writes to it at each phase
  /// boundary; getDiskStatus reads from it without any global lock.
  ChainStatusPtr chainStatus;
  /// Shared flag owned by GcWorkerOperator. When set to true the chain
  /// processor should abort as soon as possible (after the current RPC
  /// completes) so that shutdown is not blocked indefinitely.
  std::shared_ptr<const std::atomic<bool>> stopping;
  UtcTime lastWorkerGcTime;
  UtcTime currentWorkerGcTime;
  /// blobChangeLog updated by GcChainProcessor
  std::shared_ptr<std::vector<BlobChangeLog>> blobChangeLog;

  bool isStopping() const noexcept { return stopping && stopping->load(std::memory_order_relaxed); }
};

/**
 * @brief Returns the effective access time from the encoded accessTimestamp.
 *
 * The primary timestamp represents actual read access.  The secondary
 * timestamp comes from "check" operations that temporarily extend the
 * blob's lifetime.  If the secondary timestamp is recent (within
 * @p secondaryValidDuration of @p now), the result is max(primary, secondary).
 * Otherwise only the primary timestamp is used, preventing stale check
 * timestamps from keeping blobs alive indefinitely.
 */
inline UtcTime latestAccessTime(storage::AccessTimestamp accessTimestamp,
                                UtcTime now,
                                Duration secondaryValidDuration) {
  auto primary = accessTimestamp.primaryTs();
  auto secondary = accessTimestamp.secondaryTs();
  auto secondaryTime = UtcTime::fromSeconds(secondary);
  // Use secondary only if it is within the valid duration from now.
  if (secondary > 0 && now <= secondaryTime + secondaryValidDuration) {
    return UtcTime::fromSeconds(std::max(primary, secondary));
  }
  return UtcTime::fromSeconds(primary);
}

}  // namespace hf3fs::gc_worker::server
