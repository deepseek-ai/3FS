#include "client/blob_kv/ChunkPlacement.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <folly/Random.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <utility>

#include "fbs/mgmtd/NodeInfo.h"

namespace hf3fs::blob_kv {
namespace {

constexpr Duration kMaxSteadyRefreshJitter = 5_min;

Duration randomJitter(Duration maxJitter) {
  const int64_t maxJitterUs = maxJitter.asUs().count();
  if (maxJitterUs <= 0) {
    return Duration::zero();
  }
  return Duration(std::chrono::microseconds(folly::Random::rand64(static_cast<uint64_t>(maxJitterUs))));
}

// Resolves only `crChainTableId`'s CR->EC group mapping from `routing` (same indexing rule as BalancedChainAllocator),
// avoiding building vectors for unrelated tables or crashing on unrelated mappings.
struct ResolvedEcGroups {
  const std::vector<flat::ChainId> *ecChains = nullptr;
  uint32_t ecGroupSize = 0;
  folly::F14FastMap<flat::ChainId, size_t> ecChainStartByCrChain;

  static ResolvedEcGroups fromRouting(const flat::RoutingInfo &routing, flat::ChainTableId crChainTableId) {
    ResolvedEcGroups resolved;
    const flat::CrEcMappingInfo *ecMapping = nullptr;
    for (const auto &[mappingId, candidate] : routing.crEcMappings) {
      if (candidate.crChainTableId == crChainTableId) {
        ecMapping = &candidate;
        break;
      }
    }
    if (ecMapping == nullptr) {
      return resolved;
    }
    const uint32_t ecGroupSize = ecMapping->getEcGroupSize();
    const flat::ChainTable *crTable =
        ecMapping->crChainTableVersion != flat::ChainTableVersion(0)
            ? routing.getChainTable(ecMapping->crChainTableId, ecMapping->crChainTableVersion)
            : nullptr;
    const flat::ChainTable *ecTable =
        ecMapping->ecChainTableVersion != flat::ChainTableVersion(0)
            ? routing.getChainTable(ecMapping->ecChainTableId, ecMapping->ecChainTableVersion)
            : nullptr;
    if (crTable == nullptr || ecTable == nullptr || ecMapping->crGroupSize == 0 || ecGroupSize == 0 ||
        ecTable->chains.size() < ecGroupSize) {
      XLOGF(WARN,
            "BlobKV placement: invalid EC mapping {} for CR table {} (cr {}@{} found={}, ec {}@{} found={}, "
            "crGroupSize={}, ecGroupSize={}), judging chains by replicas only",
            ecMapping->crEcMappingId,
            crChainTableId,
            ecMapping->crChainTableId,
            ecMapping->crChainTableVersion,
            crTable != nullptr,
            ecMapping->ecChainTableId,
            ecMapping->ecChainTableVersion,
            ecTable != nullptr,
            ecMapping->crGroupSize,
            ecGroupSize);
      return resolved;
    }

    resolved.ecChains = &ecTable->chains;
    resolved.ecGroupSize = ecGroupSize;
    resolved.ecChainStartByCrChain.reserve(crTable->chains.size());
    for (size_t crChainIdx = 0; crChainIdx < crTable->chains.size(); ++crChainIdx) {
      const size_t groupIdx = crChainIdx / ecMapping->crGroupSize;
      resolved.ecChainStartByCrChain.emplace(crTable->chains[crChainIdx], groupIdx * ecGroupSize);
    }
    return resolved;
  }

  template <typename Fn>
  void forEachEcChain(flat::ChainId crChainId, Fn &&fn) const {
    if (ecChains == nullptr || ecGroupSize == 0) {
      return;
    }
    const auto startIt = ecChainStartByCrChain.find(crChainId);
    if (startIt == ecChainStartByCrChain.end()) {
      return;
    }
    const size_t ecTableSize = ecChains->size();
    for (uint32_t offset = 0; offset < ecGroupSize; ++offset) {
      fn((*ecChains)[(startIt->second + offset) % ecTableSize]);
    }
  }
};

}  // namespace

std::vector<storage::NodeId> relevantStorageNodes(const flat::RoutingInfo &routing,
                                                  flat::ChainTableId crChainTableId,
                                                  std::span<const flat::ChainId> chainIds) {
  const ResolvedEcGroups ecGroups = ResolvedEcGroups::fromRouting(routing, crChainTableId);
  folly::F14FastSet<flat::ChainId> visitedChainIds;
  visitedChainIds.reserve(chainIds.size());
  folly::F14FastSet<flat::NodeId> relevantNodeIds;

  auto collectChainNodes = [&](flat::ChainId chainId) {
    if (!visitedChainIds.insert(chainId).second) {
      return;
    }
    const flat::ChainInfo *chainInfo = routing.getChain(chainId);
    if (chainInfo == nullptr) {
      return;
    }
    for (const flat::ChainTargetInfo &target : chainInfo->targets) {
      const flat::TargetInfo *targetInfo = routing.getTarget(target.targetId);
      if (targetInfo != nullptr && targetInfo->nodeId.has_value()) {
        relevantNodeIds.insert(*targetInfo->nodeId);
      }
    }
  };

  for (const flat::ChainId crChainId : chainIds) {
    collectChainNodes(crChainId);
    ecGroups.forEachEcChain(crChainId, collectChainNodes);
  }

  std::vector<storage::NodeId> activeStorageNodes;
  activeStorageNodes.reserve(relevantNodeIds.size());
  const auto isActiveNode = flat::selectActiveNode();
  for (const flat::NodeId nodeId : relevantNodeIds) {
    const flat::NodeInfo *nodeInfo = routing.getNode(nodeId);
    if (nodeInfo != nullptr && nodeInfo->type == flat::NodeType::STORAGE && isActiveNode(*nodeInfo)) {
      activeStorageNodes.push_back(storage::NodeId(nodeId));
    }
  }
  return activeStorageNodes;
}

ChainPressure buildChainPressure(const flat::RoutingInfo &routing,
                                 flat::ChainTableId crChainTableId,
                                 std::span<const flat::ChainId> chainIds,
                                 std::span<const storage::SpaceInfoRsp> reports,
                                 SteadyClock::time_point sampledAt) {
  const ResolvedEcGroups ecGroups = ResolvedEcGroups::fromRouting(routing, crChainTableId);
  folly::F14FastMap<flat::ChainId, double> maxUsageByChain;
  for (const storage::SpaceInfoRsp &report : reports) {
    for (const storage::SpaceInfo &disk : report.spaceInfos) {
      if (disk.capacity == 0) {
        continue;
      }
      const uint64_t clampedFree = std::min(disk.free, disk.capacity);
      const double diskUsage = 1.0 - static_cast<double>(clampedFree) / static_cast<double>(disk.capacity);
      if (!std::isfinite(diskUsage)) {
        continue;
      }
      for (const flat::TargetId targetId : disk.targetIds) {
        const flat::TargetInfo *targetInfo = routing.getTarget(targetId);
        if (targetInfo == nullptr) {
          continue;
        }
        auto [it, inserted] = maxUsageByChain.emplace(targetInfo->chainId, diskUsage);
        if (!inserted && diskUsage > it->second) {
          it->second = diskUsage;
        }
      }
    }
  }

  ChainPressure pressure;
  pressure.sampledAt = sampledAt;
  pressure.usageByChain.reserve(chainIds.size());
  for (const flat::ChainId crChainId : chainIds) {
    const auto crIt = maxUsageByChain.find(crChainId);
    if (crIt == maxUsageByChain.end()) {
      pressure.usageByChain.push_back(kUnmeasuredChainUsage);
      ++pressure.unmeasuredChains;
      continue;
    }
    double groupFullestUsage = crIt->second;
    ecGroups.forEachEcChain(crChainId, [&](flat::ChainId ecChainId) {
      if (const auto ecUsageIt = maxUsageByChain.find(ecChainId); ecUsageIt != maxUsageByChain.end()) {
        groupFullestUsage = std::max(groupFullestUsage, ecUsageIt->second);
      }
    });
    pressure.usageByChain.push_back(groupFullestUsage);
  }
  return pressure;
}

bool ChainPressure::meetsCoverage(double minChainCoverage) const {
  const size_t totalChains = usageByChain.size();
  if (totalChains == 0 || unmeasuredChains >= totalChains) {
    return false;
  }
  const double requiredCoverage = std::isfinite(minChainCoverage) ? std::clamp(minChainCoverage, 0.0, 1.0) : 1.0;
  const size_t measuredChains = totalChains - unmeasuredChains;
  const double measuredCoverage = static_cast<double>(measuredChains) / static_cast<double>(totalChains);
  return measuredCoverage + 1e-12 >= requiredCoverage;
}

PlacementChoice chooseCandidate(std::span<const double> candidateUsages,
                                double lowThreshold,
                                double emergencyThreshold,
                                double unitRandom) {
  assert(!candidateUsages.empty() && candidateUsages.size() <= kMaxPlacementCandidateCount);
  if (candidateUsages.empty()) {
    return {};
  }
  const double sanitizedEmergency = std::isfinite(emergencyThreshold) ? std::clamp(emergencyThreshold, 0.0, 1.0) : 0.0;
  // Clamp lowThreshold to [0, sanitizedEmergency] so lowering emergency_threshold alone or concurrent reloads stay
  // well-defined (low >= emergency acts as a step threshold at emergency_threshold).
  const double clampedLow =
      std::isfinite(lowThreshold) ? std::clamp(lowThreshold, 0.0, sanitizedEmergency) : sanitizedEmergency;
  const size_t candidateCount = std::min<size_t>(candidateUsages.size(), kMaxPlacementCandidateCount);
  std::array<double, kMaxPlacementCandidateCount> weights{};
  double totalWeight = 0.0;
  size_t lastPositiveIndex = 0;
  bool hasPositiveWeight = false;
  size_t leastLoadedIndex = 0;
  double leastLoadedUsage = kUnmeasuredChainUsage;

  for (size_t index = 0; index < candidateCount; ++index) {
    const double usage =
        std::isfinite(candidateUsages[index]) ? std::clamp(candidateUsages[index], 0.0, 1.0) : kUnmeasuredChainUsage;
    if (index == 0 || usage < leastLoadedUsage) {
      leastLoadedIndex = index;
      leastLoadedUsage = usage;
    }
    if (usage < sanitizedEmergency) {
      weights[index] = (sanitizedEmergency > clampedLow) ? (sanitizedEmergency - std::max(usage, clampedLow)) : 1.0;
      totalWeight += weights[index];
      lastPositiveIndex = index;
      hasPositiveWeight = true;
    }
  }

  if (!hasPositiveWeight) {
    return {.candidateIndex = leastLoadedIndex, .outcome = PlacementOutcome::kAllAboveEmergency};
  }

  const double sanitizedRandom = (unitRandom >= 0.0) ? std::min(unitRandom, 1.0) : 0.0;
  double remainingTarget = sanitizedRandom * totalWeight;
  for (size_t index = 0; index < lastPositiveIndex; ++index) {
    if (remainingTarget < weights[index]) {
      return {.candidateIndex = index, .outcome = PlacementOutcome::kBalanced};
    }
    remainingTarget -= weights[index];
  }
  return {.candidateIndex = lastPositiveIndex, .outcome = PlacementOutcome::kBalanced};
}

ChunkPlacer::ChunkPlacer(const PlacementConfig &placementConfig,
                         Target target,
                         storage::client::StorageClient &storageClient,
                         hf3fs::client::ICommonMgmtdClient &mgmtdClient,
                         folly::Executor::KeepAlive<> executor)
    : placementConfig_(placementConfig),
      target_(std::move(target)),
      storageClient_(storageClient),
      mgmtdClient_(mgmtdClient),
      bgRunner_(std::move(executor)) {}

ChunkPlacer::~ChunkPlacer() { stop(); }

void ChunkPlacer::stop() { folly::coro::blockingWait(bgRunner_.stopAll()); }

void ChunkPlacer::startSampling() {
  bgRunner_.start(
      "blobkv_placement",
      [this]() -> CoTask<void> { return refreshLoopStep(); },
      [this]() -> Duration {
        const Duration refreshInterval = placementConfig_.refresh_interval();
        return refreshInterval + randomJitter(std::min(kMaxSteadyRefreshJitter, refreshInterval));
      });
}

CoTask<void> ChunkPlacer::refreshLoopStep() {
  if (placementConfig_.strategy() == PlacementStrategy::Random) {
    co_return;
  }
  co_await refreshOnce();
}

CoTryTask<storage::SpaceInfoRsp> ChunkPlacer::querySpaceInfoAfter(Duration delay, storage::NodeId nodeId) {
  if (delay > Duration::zero()) {
    co_await folly::coro::sleep(delay);
  }
  const CancellationToken &cancelToken = co_await folly::coro::co_current_cancellation_token;
  if (cancelToken.isCancellationRequested()) {
    co_yield folly::coro::co_cancelled;
  }
  co_return co_await storageClient_.querySpaceInfo(nodeId);
}

CoTask<void> ChunkPlacer::refreshOnce() {
  const auto routing = mgmtdClient_.getRoutingInfo();
  if (!routing || !routing->raw()) {
    XLOGF(WARN, "BlobKV placement: no HDD routing to sample disk usage");
    co_return;
  }
  std::vector<storage::NodeId> nodes = relevantStorageNodes(*routing->raw(), target_.chunkChainTableId, target_.chains);
  if (nodes.empty()) {
    co_return;
  }

  std::shuffle(nodes.begin(), nodes.end(), folly::ThreadLocalPRNG{});
  const Duration sampleSpread = std::max(Duration::zero(), placementConfig_.sample_spread());
  const Duration gap = Duration(std::chrono::nanoseconds(sampleSpread) / nodes.size());
  const Duration phase = randomJitter(gap);

  std::vector<CoTryTask<storage::SpaceInfoRsp>> queries;
  queries.reserve(nodes.size());
  for (size_t index = 0; index < nodes.size(); ++index) {
    queries.push_back(querySpaceInfoAfter(phase + gap * index, nodes[index]));
  }
  std::vector<Result<storage::SpaceInfoRsp>> responses = co_await folly::coro::collectAllRange(std::move(queries));

  std::vector<storage::SpaceInfoRsp> reports;
  reports.reserve(responses.size());
  uint64_t failedNodes = 0;
  for (Result<storage::SpaceInfoRsp> &response : responses) {
    if (response.hasError()) {
      ++failedNodes;
      continue;
    }
    reports.push_back(std::move(*response));
  }
  if (failedNodes > 0) {
    placement_sample_failed_nodes.addSample(failedNodes);
    XLOGF(WARN, "BlobKV placement: {} of {} storage nodes failed to report disk usage", failedNodes, nodes.size());
  }
  if (reports.empty()) {
    // Preserve any existing snapshot until maxPlacementSampleAge expires rather than replacing it with a blind one.
    co_return;
  }

  ChainPressure pressure =
      buildChainPressure(*routing->raw(), target_.chunkChainTableId, target_.chains, reports, SteadyClock::now());
  if (pressure.unmeasuredChains > 0) {
    placement_sample_unmeasured_chains.addSample(pressure.unmeasuredChains);
  }
  const double minChainCoverage = placementConfig_.min_chain_coverage();
  if (!pressure.meetsCoverage(minChainCoverage)) {
    const size_t measuredChains = target_.chains.size() - pressure.unmeasuredChains;
    XLOGF(WARN,
          "BlobKV placement: measured chain coverage {}/{} below min_chain_coverage {:.2f}, keeping previous snapshot",
          measuredChains,
          target_.chains.size(),
          minChainCoverage);
    co_return;
  }
  chainPressure_.store(std::make_shared<const ChainPressure>(std::move(pressure)));
  placement_samples.addSample(1);
}

void ChunkPlacer::allocateChunkUuids(const Uuid &tableId, std::span<Uuid> chunkUuids) {
  if (chunkUuids.empty()) {
    return;
  }
  switch (placementConfig_.strategy()) {
    case PlacementStrategy::Random:
      for (Uuid &chunkUuid : chunkUuids) {
        chunkUuid = Uuid::random();
      }
      return;
    case PlacementStrategy::Headroom:
      break;
  }
  std::call_once(samplingOnce_, [this] { startSampling(); });

  const std::shared_ptr<const ChainPressure> pressureSnapshot = chainPressure_.load();
  const Duration maxSampleAge = maxPlacementSampleAge(placementConfig_.refresh_interval());
  if (!pressureSnapshot || pressureSnapshot->usageByChain.size() != target_.chains.size() ||
      SteadyClock::now() - pressureSnapshot->sampledAt > maxSampleAge) {
    for (Uuid &chunkUuid : chunkUuids) {
      chunkUuid = Uuid::random();
    }
    recordPlacementDecisions(PlacementOutcome::kNoSample, static_cast<int64_t>(chunkUuids.size()));
    return;
  }

  const size_t candidateCount = std::clamp<size_t>(placementConfig_.candidate_count(), 2, kMaxPlacementCandidateCount);
  const double lowThreshold = placementConfig_.low_threshold();
  const double emergencyThreshold = placementConfig_.emergency_threshold();
  int64_t balancedCount = 0;
  int64_t allAboveEmergencyCount = 0;
  std::array<Uuid, kMaxPlacementCandidateCount> candidateUuids;
  std::array<double, kMaxPlacementCandidateCount> candidateUsages;

  for (Uuid &outUuid : chunkUuids) {
    for (size_t index = 0; index < candidateCount; ++index) {
      const Uuid candidateUuid = Uuid::random();
      const auto blobBytes = encodeChunkStoreBlobIdBytes(target_.subtype, tableId, candidateUuid);
      const size_t chainIndex =
          target_.chainMapper->mapBytesToIndex(tableId,
                                               std::string_view(blobBytes.data(), blobBytes.size()),
                                               target_.chains.size());
      candidateUuids[index] = candidateUuid;
      candidateUsages[index] = pressureSnapshot->usageByChain[chainIndex];
    }
    const PlacementChoice choice = chooseCandidate(std::span<const double>(candidateUsages.data(), candidateCount),
                                                   lowThreshold,
                                                   emergencyThreshold,
                                                   folly::Random::randDouble01());
    outUuid = candidateUuids[choice.candidateIndex];
    if (choice.outcome == PlacementOutcome::kBalanced) {
      ++balancedCount;
    } else {
      ++allAboveEmergencyCount;
    }
  }

  recordPlacementDecisions(PlacementOutcome::kBalanced, balancedCount);
  recordPlacementDecisions(PlacementOutcome::kAllAboveEmergency, allAboveEmergencyCount);
}

}  // namespace hf3fs::blob_kv
