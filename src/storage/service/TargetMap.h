#pragma once

#include <atomic>
#include <chrono>
#include <common/utils/RobinHood.h>
#include <folly/CancellationToken.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "client/mgmtd/RoutingInfo.h"
#include "common/serde/Serde.h"
#include "common/utils/ConstructLog.h"
#include "common/utils/Coroutine.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/NodeInfo.h"
#include "fbs/mgmtd/TargetInfo.h"
#include "fbs/storage/Common.h"
#include "storage/store/StorageTarget.h"

namespace hf3fs::test {
struct TargetMapHelper;
}

namespace hf3fs::storage {

struct TargetOfflineEvent {
  std::string reason;
  TargetId targetId;
  ChainId chainId;
  ChainVer chainVersion;
  uint32_t diskIndex;
  Path path;
  flat::LocalTargetState previousLocalState;
  flat::PublicTargetState publicState;
};

class TargetMap {
 public:
  // [observers] clone current map.
  std::shared_ptr<TargetMap> clone() const { return std::make_shared<TargetMap>(*this); }

  // [observers] get target id by chain id.
  Result<TargetId> getTargetId(ChainId chainId) const;
  std::optional<ChainVer> getChainVersion(ChainId chainId) const;

  // [observers] get target by target id.
  Result<const Target *> getTarget(TargetId targetId) const;

  enum class VersionCheck { Exact, AllowOlderRequest, Ignore };

  // The returned target is available and lives as long as this snapshot. A newer request
  // requires a refresh. Accepting an older request also signals a refresh to its caller.
  Result<const Target *> getByChainId(VersionedChainId vChainId,
                                      VersionCheck check,
                                      bool *needsRefresh = nullptr) const;
  Result<const Target *> getByChainId(VersionedChainId vChainId,
                                      bool allowOutdatedChainVer,
                                      bool *localStale = nullptr) const {
    return getByChainId(vChainId, allowOutdatedChainVer ? VersionCheck::Ignore : VersionCheck::Exact, localStale);
  }

  // [observers]
  auto &getTargets() const { return targets_; }

  // [observers]
  auto &syncingChains() const { return syncingChains_; }

  // [modifiers] add a new target.
  Result<Void> addStorageTarget(const std::shared_ptr<StorageTarget> &storageTarget);

  // [modifiers] get target by target id.
  Result<Target *> getMutableTarget(TargetId targetId);

  // [modifiers] sync receive is started.
  Result<Void> syncReceiveDone(VersionedChainId vChainId);

  // [modifiers] update by routing info.
  Result<Void> updateRouting(std::shared_ptr<hf3fs::client::RoutingInfo> r, bool log = true);
  Result<Void> updateRouting(std::shared_ptr<hf3fs::client::RoutingInfo> r,
                             bool log,
                             std::vector<TargetOfflineEvent> *offlineEvents);

  // [modifiers] set target as offline.
  Result<Void> removeTarget(TargetId targetId);

  // [modifiers] set target as offline.
  Result<Void> offlineTarget(TargetId targetId);
  Result<Void> offlineTarget(TargetId targetId, std::vector<TargetOfflineEvent> *offlineEvents);

  // [modifiers] set targets in path as offline.
  Result<Void> offlineTargets(const Path &path);
  Result<Void> offlineTargets(const Path &path,
                              std::string_view reason,
                              std::vector<TargetOfflineEvent> *offlineEvents);

  Result<Void> enableTarget(TargetId targetId, std::optional<ChainId> chainId);

  // [modifiers] reject create chunk for targets in path.
  Result<Void> updateDiskState(const Path &path, bool lowSpace, bool rejectCreateChunk);

  // [modifiers] update target/disk state in batch.
  Result<Void> batchUpdateDiskState(const robin_hood::unordered_map<Path, std::pair<bool, bool>> &state);

  // [modifiers] update last verify time of target.
  Result<Void> completeVerification(TargetId targetId);

  // update local state.
  static hf3fs::flat::LocalTargetState updateLocalState(hf3fs::flat::LocalTargetState localState,
                                                        hf3fs::flat::PublicTargetState publicState);

 private:
  // The chain state of a local target before an update replaces it.
  struct PreviousChainState {
    std::shared_ptr<const ChainRouting> chainRouting;
    flat::PublicTargetState publicState;
    bool isHead;
    bool isTail;
  };
  static PreviousChainState resetChainState(Target &target);

  Result<const flat::NodeInfo *> getSuccessorNodeInfo(TargetId targetId) const;
  // Find the local member and resolve the successor before cloning the map for a peer update.
  Result<size_t> checkChainRouting(const ChainRouting &routing) const;
  Result<Void> installChainRouting(const ChainRouting &routing, size_t localIndex);

  // Move the local target at `it` to a version of its chain. Routing snapshots and chain routing
  // from a peer share these transitions: `snapshot` is null for the latter.
  Result<Void> updateChain(VersionedChainId vChainId,
                           const std::vector<flat::ChainTargetInfo> &members,
                           std::vector<flat::ChainTargetInfo>::const_iterator it,
                           const flat::RoutingInfo *snapshot,
                           const PreviousChainState &previous,
                           bool log,
                           std::vector<TargetOfflineEvent> *offlineEvents);

  friend struct test::TargetMapHelper;
  friend class AtomicallyTargetMap;
  robin_hood::unordered_map<TargetId, Target> targets_;
  flat::RoutingInfoVersion routingInfoVersion_;
  robin_hood::unordered_map<ChainId, TargetId> chainToTarget_;
  // Chain routing from peers that is newer than the last routing snapshot.
  robin_hood::unordered_map<ChainId, std::shared_ptr<const ChainRouting>> carriedChains_;
  std::vector<VersionedChainId> syncingChains_;
  robin_hood::unordered_map<TargetId, std::pair<bool, UtcTime>> disabledMap_;  // <disabled, disabledTimestamp>
  robin_hood::unordered_map<TargetId, flat::NodeId> targetNodeIds_;
  robin_hood::unordered_map<flat::NodeId, flat::NodeInfo> nodeInfos_;
};

class AtomicallyTargetMap {
 public:
  // [observers] get a snapshot of target map.
  auto snapshot() const { return targetMap_.load(); }

  // [observers] get target by chain id.
  Result<std::shared_ptr<const Target>> getByChainId(VersionedChainId vChainId,
                                                     bool allowOutdatedChainVer = false) const;

  // The caller holds the snapshot for the lifetime of the returned target.
  Result<const Target *> getByChainId(const std::shared_ptr<const TargetMap> &map,
                                      VersionedChainId vChainId,
                                      bool allowOutdatedChainVer = false) const;

  // [observers] get target by its id.
  Result<std::shared_ptr<const Target>> getByTargetId(TargetId targetId) const;

  // Return when this chain changes version, disappears, or the deadline expires.
  CoTask<void> waitForChainVersionChange(VersionedChainId observed, std::chrono::steady_clock::time_point deadline);

  // [modifiers] set update callback.
  void setUpdateCallback(auto &&func) {
    auto lock = std::unique_lock(mutex_);
    updateCallback_ = std::forward<decltype(func)>(func);
  }

  // [modifiers] set a callback invoked (at most once concurrently) when getByChainId detects
  // that a request's chainVer exceeds the local target's version, meaning local routing info
  // is stale. The callback is responsible for de-duplication and triggering a fast refresh.
  void setOnStaleRoutingInfo(std::function<void()> cb) { onStaleRoutingInfo_ = std::move(cb); }

  // [modifiers] add a target.
  Result<Void> addStorageTarget(std::shared_ptr<StorageTarget> storageTarget);

  // [modifiers] sync receive is done.
  Result<Void> syncReceiveDone(VersionedChainId vChainId, const serde::CallContext *ctx = nullptr);

  // [modifiers] update by routing info.
  Result<Void> updateRouting(std::shared_ptr<hf3fs::client::RoutingInfo> r);

  // [modifiers] follow a newer version of a locally hosted chain as described by a storage peer.
  Result<Void> updateChainRouting(const ChainRouting &routing);

  // [modifiers] set target as offline.
  Result<Void> removeTarget(TargetId targetId);

  // [modifiers] set target as offline.
  Result<Void> offlineTarget(TargetId targetId, const serde::CallContext *ctx = nullptr);

  // [modifiers] set targets in path as offline.
  Result<Void> offlineTargets(const Path &path);
  Result<Void> offlineTargets(const Path &path, std::string_view reason);

  Result<Void> enableTarget(TargetId targetId, std::optional<ChainId> chainId);

  // [modifiers] reject create chunk for targets in path.
  Result<Void> updateDiskState(const Path &path, bool lowSpace, bool rejectCreateChunk);

  // [modifiers] update target/disk state in batch.
  Result<Void> batchUpdateDiskState(const robin_hood::unordered_map<Path, std::pair<bool, bool>> &state);

  // [modifiers] update last verify time of target.
  Result<Void> completeVerification(TargetId targetId);

  // [modifiers] update target used size.
  void updateTargetUsedSize();

  // [modifiers] release target map.
  void release() { targetMap_.store(nullptr); }

 protected:
  // [modifiers] update target map atomically.
  Result<Void> updateTargetMap(auto &&updateFunc, bool chainVersionsMayChange = false);
  Result<Void> updateTargetMapLocked(std::unique_lock<std::mutex> lock, auto &&updateFunc, bool chainVersionsMayChange);

 private:
  friend struct test::TargetMapHelper;
  ConstructLog<"storage::AtomicallyTargetMap"> constructLog_;
  std::mutex mutex_;  // for update operation.
  std::function<void(const TargetMap &)> updateCallback_ = [](auto) {};
  folly::atomic_shared_ptr<const TargetMap> targetMap_{std::make_shared<const TargetMap>()};
  std::mutex publicationMutex_;
  folly::CancellationSource publication_{folly::CancellationSource::invalid()};
  // When set, called (at most once concurrently) when a request's chainVer exceeds the local
  // target's chainVer, signalling that local routing info is stale.
  std::function<void()> onStaleRoutingInfo_;
};

}  // namespace hf3fs::storage
