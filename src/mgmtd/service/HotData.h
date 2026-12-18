#pragma once

#include <atomic>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <memory>

#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::mgmtd {

/// Per-node hot data updated by heartbeat. Lives outside RCU to avoid deep-copy overhead.
/// All fields are mutable atomic — safe to read/write through const references
/// (ConcurrentHashMap only exposes const iterators).
struct NodeHotData {
  mutable std::atomic<int64_t> lastHeartbeatTsUs{0};
  mutable std::atomic<int64_t> steadyTsNs{0};
  mutable std::atomic<uint64_t> hbVersion{0};

  void setLastHeartbeatTs(UtcTime ts) const { lastHeartbeatTsUs.store(ts.toMicroseconds(), std::memory_order_relaxed); }
  UtcTime getLastHeartbeatTs() const {
    return UtcTime::fromMicroseconds(lastHeartbeatTsUs.load(std::memory_order_relaxed));
  }

  void setSteadyTs(SteadyTime ts) const { steadyTsNs.store(ts.time_since_epoch().count(), std::memory_order_relaxed); }
  SteadyTime getSteadyTs() const {
    return SteadyTime(SteadyTime::duration(steadyTsNs.load(std::memory_order_relaxed)));
  }

  void setHbVersion(flat::HeartbeatVersion v) const { hbVersion.store(v.toUnderType(), std::memory_order_relaxed); }
  flat::HeartbeatVersion getHbVersion() const {
    return flat::HeartbeatVersion(hbVersion.load(std::memory_order_relaxed));
  }

  /// Atomically advance hbVersion to newVer if newVer > current.
  /// Returns true on success, false if current >= newVer (stale heartbeat).
  bool tryAdvanceHbVersion(flat::HeartbeatVersion newVer) const {
    auto cur = hbVersion.load(std::memory_order_relaxed);
    while (cur < newVer.toUnderType()) {
      if (hbVersion.compare_exchange_weak(cur, newVer.toUnderType(), std::memory_order_relaxed)) {
        return true;
      }
      // cur is updated by compare_exchange_weak on failure
    }
    return false;  // current >= newVer, stale
  }
};

/// Per-target hot data updated by heartbeat. Lives outside RCU to avoid deep-copy overhead.
/// All fields are mutable atomic — safe to read/write through const references.
struct TargetHotData {
  mutable std::atomic<uint64_t> usedSize{0};
  mutable std::atomic<int64_t> steadyTsNs{0};

  void setUsedSize(uint64_t s) const { usedSize.store(s, std::memory_order_relaxed); }
  uint64_t getUsedSize() const { return usedSize.load(std::memory_order_relaxed); }

  void setSteadyTs(SteadyTime ts) const { steadyTsNs.store(ts.time_since_epoch().count(), std::memory_order_relaxed); }
  SteadyTime getSteadyTs() const {
    return SteadyTime(SteadyTime::duration(steadyTsNs.load(std::memory_order_relaxed)));
  }
};

/// Container for all hot data. Keyed by NodeId / TargetId.
///
/// Values are stored as std::unique_ptr so that references/pointers to
/// NodeHotData / TargetHotData remain valid regardless of ConcurrentHashMap
/// internal reorganizations (folly::ConcurrentHashMap non-SIMD does not
/// guarantee reference stability across rehashes; unique_ptr sidesteps it
/// by keeping the payload on the heap at a fixed address).
///
/// Reads of the atomic fields inside each entry are lock-free. Inserts are
/// internally synchronized by ConcurrentHashMap.
struct HotData {
  folly::ConcurrentHashMap<flat::NodeId, std::unique_ptr<NodeHotData>> nodes;
  folly::ConcurrentHashMap<flat::TargetId, std::unique_ptr<TargetHotData>> targets;

  /// Get or create a node entry. Safe to call concurrently.
  const NodeHotData &getOrCreateNode(flat::NodeId id) {
    if (auto it = nodes.find(id); it != nodes.cend()) return *it->second;
    auto [it, _] = nodes.try_emplace(id, std::make_unique<NodeHotData>());
    return *it->second;
  }

  /// Get or create a target entry. Safe to call concurrently.
  const TargetHotData &getOrCreateTarget(flat::TargetId id) {
    if (auto it = targets.find(id); it != targets.cend()) return *it->second;
    auto [it, _] = targets.try_emplace(id, std::make_unique<TargetHotData>());
    return *it->second;
  }

  /// Find a node entry (lock-free). Returns nullptr if not found.
  /// The returned pointer is stable for the lifetime of MgmtdState
  /// because entries are never erased and payloads live on the heap.
  const NodeHotData *findNode(flat::NodeId id) const {
    auto it = nodes.find(id);
    return it != nodes.cend() ? it->second.get() : nullptr;
  }

  /// Find a target entry (lock-free). Returns nullptr if not found.
  const TargetHotData *findTarget(flat::TargetId id) const {
    auto it = targets.find(id);
    return it != targets.cend() ? it->second.get() : nullptr;
  }

  // No erase/clear: HotData is append-only. Combined with unique_ptr values,
  // this guarantees that pointers returned by findNode()/findTarget() remain
  // valid for the lifetime of MgmtdState. See MgmtdLeaseExtender.cc for rationale.
};

}  // namespace hf3fs::mgmtd
