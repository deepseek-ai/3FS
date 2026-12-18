#pragma once

#include <algorithm>
#include <cstddef>
#include <folly/Executor.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/ChainMapper.h"
#include "client/blob_kv/Metrics.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/app/NodeId.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "fbs/storage/Common.h"

namespace hf3fs::blob_kv {

// Where new chunks go. A chunk's chain follows from its UUID alone (ChainMapper), so ChunkPlacer::allocateChunkUuids
// draws `candidate_count` random UUIDs per chunk and chooses one with probability proportional to clamped headroom
// above `max(chainUsage, lowThreshold)` up to `emergencyThreshold`, where `chainUsage` is the fullest sampled disk
// among its CR replicas and mapped EC group. Chains at or below `lowThreshold` share equal weight (uniform random);
// unmeasured chains default to 1.0 (full / zero headroom, matching BalancedChainAllocator).
// Readers and maintenance find the chunk from its UUID as before; nothing stored changes.

inline constexpr double kUnmeasuredChainUsage = 1.0;

[[nodiscard]] inline Duration maxPlacementSampleAge(Duration refreshInterval) {
  return std::max(Duration(30_min), refreshInterval * 3);
}

// Per-chain fullest disk usage in [0.0, 1.0] aligned with ChunkStore::chains().
// Chains with zero sampled CR targets are assigned kUnmeasuredChainUsage (1.0) and counted in `unmeasuredChains`.
struct ChainPressure {
  std::vector<double> usageByChain;
  size_t unmeasuredChains = 0;
  SteadyClock::time_point sampledAt{};

  [[nodiscard]] bool meetsCoverage(double minChainCoverage) const;
};

struct PlacementChoice {
  size_t candidateIndex = 0;
  PlacementOutcome outcome = PlacementOutcome::kBalanced;
};

// Returns active STORAGE nodes hosting targets in `chainIds` or their mapped EC groups for `crChainTableId`.
[[nodiscard]] std::vector<storage::NodeId> relevantStorageNodes(const flat::RoutingInfo &routing,
                                                                flat::ChainTableId crChainTableId,
                                                                std::span<const flat::ChainId> chainIds);

// Computes each CR chain's fullest sampled disk usage across its sampled CR replicas and (if `crChainTableId` has an
// EC mapping in `routing`) any sampled EC group chains. Chains with zero sampled CR targets get kUnmeasuredChainUsage.
[[nodiscard]] ChainPressure buildChainPressure(const flat::RoutingInfo &routing,
                                               flat::ChainTableId crChainTableId,
                                               std::span<const flat::ChainId> chainIds,
                                               std::span<const storage::SpaceInfoRsp> reports,
                                               SteadyClock::time_point sampledAt);

// Selects one candidate from `candidateUsages` (1..kMaxPlacementCandidateCount) by clamped headroom:
// - Candidates below `emergencyThreshold` get weight `emergencyThreshold - max(usage, clampedLow)` (or equal weight 1.0
//   when `clampedLow == emergencyThreshold`), where `clampedLow = clamp(lowThreshold, 0, emergencyThreshold)`, picked
//   via `unitRandom` in [0, 1) (`kBalanced`). Candidates at or below `lowThreshold` are therefore chosen uniformly.
// - Otherwise (every candidate at or above `emergencyThreshold`) picks the candidate with lowest usage
//   (`kAllAboveEmergency`).
[[nodiscard]] PlacementChoice chooseCandidate(std::span<const double> candidateUsages,
                                              double lowThreshold,
                                              double emergencyThreshold,
                                              double unitRandom);

// Owns background disk-usage sampling and batched chunk UUID allocation for one ChunkStore.
class ChunkPlacer {
 public:
  /// Immutable routing snapshot defining where this placer hashes candidate UUIDs and samples disk pressure.
  struct Target {
    storage::DataChunkSubtype subtype;
    std::shared_ptr<const ChainMapper> chainMapper;
    flat::ChainTableId chunkChainTableId{0};
    std::vector<flat::ChainId> chains;
  };

  ChunkPlacer(const PlacementConfig &placementConfig,
              Target target,
              storage::client::StorageClient &storageClient,
              hf3fs::client::ICommonMgmtdClient &mgmtdClient,
              folly::Executor::KeepAlive<> executor);

  ~ChunkPlacer();

  ChunkPlacer(const ChunkPlacer &) = delete;
  ChunkPlacer &operator=(const ChunkPlacer &) = delete;
  ChunkPlacer(ChunkPlacer &&) = delete;
  ChunkPlacer &operator=(ChunkPlacer &&) = delete;

  void stop();

  // Fills `chunkUuids` for `tableId` in one batch (one snapshot load, one clock check, one metric flush per outcome).
  // Lazy-starts background sampling on the first call under PlacementStrategy::Headroom.
  void allocateChunkUuids(const Uuid &tableId, std::span<Uuid> chunkUuids);

  // Runs one disk-usage refresh cycle (set sample_spread = 0s in deterministic tests to skip pacing).
  CoTask<void> refreshOnce();

 private:
  void startSampling();
  CoTask<void> refreshLoopStep();
  CoTryTask<storage::SpaceInfoRsp> querySpaceInfoAfter(Duration delay, storage::NodeId nodeId);

  const PlacementConfig &placementConfig_;
  const Target target_;
  storage::client::StorageClient &storageClient_;
  hf3fs::client::ICommonMgmtdClient &mgmtdClient_;

  BackgroundRunner bgRunner_;
  std::once_flag samplingOnce_;
  folly::atomic_shared_ptr<const ChainPressure> chainPressure_;
};

}  // namespace hf3fs::blob_kv
