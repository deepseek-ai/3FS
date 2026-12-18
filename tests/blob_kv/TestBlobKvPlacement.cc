#include <array>
#include <gtest/gtest.h>
#include <limits>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChainMapper.h"
#include "client/blob_kv/ChunkPlacement.h"

namespace hf3fs::blob_kv {
namespace {

storage::SpaceInfo makeDiskReport(uint64_t capacity, uint64_t free, std::vector<flat::TargetId> targetIds) {
  storage::SpaceInfo info;
  info.capacity = capacity;
  info.free = free;
  info.targetIds = std::move(targetIds);
  return info;
}

void addChain(flat::RoutingInfo &routing, flat::ChainId chainId, std::vector<flat::TargetId> targetIds) {
  flat::ChainInfo chain;
  chain.chainId = chainId;
  for (const flat::TargetId targetId : targetIds) {
    flat::ChainTargetInfo chainTarget;
    chainTarget.targetId = targetId;
    chain.targets.push_back(chainTarget);

    flat::TargetInfo &target = routing.targets[targetId];
    target.targetId = targetId;
    target.chainId = chainId;
  }
  routing.chains[chainId] = chain;
}

void addTargetAndNode(flat::RoutingInfo &routing,
                      flat::TargetId targetId,
                      flat::NodeId nodeId,
                      flat::NodeType nodeType,
                      flat::NodeStatus nodeStatus) {
  flat::TargetInfo &target = routing.targets[targetId];
  target.targetId = targetId;
  target.nodeId = nodeId;

  if (routing.getNode(nodeId) == nullptr) {
    flat::NodeInfo node;
    node.app.nodeId = nodeId;
    node.type = nodeType;
    node.status = nodeStatus;
    routing.nodes[nodeId] = node;
  }
}

void addChainTable(flat::RoutingInfo &routing,
                   flat::ChainTableId tableId,
                   flat::ChainTableVersion version,
                   std::vector<flat::ChainId> chainIds) {
  flat::ChainTable table;
  table.chainTableId = tableId;
  table.chainTableVersion = version;
  table.chains = std::move(chainIds);
  routing.chainTables[tableId][version] = std::move(table);
}

void addCrEcMapping(flat::RoutingInfo &routing,
                    flat::CrEcMappingId mappingId,
                    flat::ChainTableId crTableId,
                    flat::ChainTableVersion crVersion,
                    flat::ChainTableId ecTableId,
                    flat::ChainTableVersion ecVersion,
                    uint32_t crGroupSize,
                    uint8_t dataFragments,
                    uint8_t parityFragments) {
  flat::CrEcMappingInfo mapping;
  mapping.crEcMappingId = mappingId;
  mapping.crChainTableId = crTableId;
  mapping.crChainTableVersion = crVersion;
  mapping.ecChainTableId = ecTableId;
  mapping.ecChainTableVersion = ecVersion;
  mapping.crGroupSize = crGroupSize;
  mapping.encodingArgs.dataFragments = dataFragments;
  mapping.encodingArgs.parityFragments = parityFragments;
  routing.crEcMappings[mappingId] = mapping;
}

TEST(BlobKvPlacement, BuildChainPressureSkipsZeroCapacityClampsFreeAndDefaultsUnmeasuredToOne) {
  flat::RoutingInfo routing;
  addChain(routing, flat::ChainId(1), {flat::TargetId(1), flat::TargetId(2)});
  addChain(routing, flat::ChainId(2), {flat::TargetId(3)});
  addChain(routing, flat::ChainId(3), {flat::TargetId(4)});

  storage::SpaceInfoRsp report;
  report.spaceInfos.push_back(makeDiskReport(100, 25, {flat::TargetId(1), flat::TargetId(2)}));
  report.spaceInfos.push_back(makeDiskReport(0, 0, {flat::TargetId(3)}));      // Zero capacity: skipped -> unmeasured.
  report.spaceInfos.push_back(makeDiskReport(100, 200, {flat::TargetId(4)}));  // free > capacity: clamped to 0.0.
  const std::vector<flat::ChainId> chainIds{flat::ChainId(1), flat::ChainId(2), flat::ChainId(3)};
  const SteadyClock::time_point sampledAt = SteadyClock::now();
  const ChainPressure pressure = buildChainPressure(routing, flat::ChainTableId(1), chainIds, {&report, 1}, sampledAt);

  ASSERT_EQ(pressure.usageByChain.size(), 3u);
  EXPECT_EQ(pressure.sampledAt, sampledAt);
  EXPECT_EQ(pressure.unmeasuredChains, 1u);
  EXPECT_DOUBLE_EQ(pressure.usageByChain[0], 0.75);
  EXPECT_DOUBLE_EQ(pressure.usageByChain[1], kUnmeasuredChainUsage);
  EXPECT_DOUBLE_EQ(pressure.usageByChain[2], 0.0);
}

TEST(BlobKvPlacement, RelevantStorageNodesFiltersByChainsAndActiveStorage) {
  flat::RoutingInfo routing;
  addChain(routing, flat::ChainId(1), {flat::TargetId(11), flat::TargetId(12)});
  addChain(routing, flat::ChainId(101), {flat::TargetId(1011)});
  addChain(routing, flat::ChainId(2), {flat::TargetId(21)});
  addTargetAndNode(routing,
                   flat::TargetId(11),
                   flat::NodeId(1),
                   flat::NodeType::STORAGE,
                   flat::NodeStatus::PRIMARY_MGMTD);
  addTargetAndNode(routing,
                   flat::TargetId(12),
                   flat::NodeId(2),
                   flat::NodeType::STORAGE,
                   flat::NodeStatus::HEARTBEAT_FAILED);
  addTargetAndNode(routing,
                   flat::TargetId(1011),
                   flat::NodeId(3),
                   flat::NodeType::STORAGE,
                   flat::NodeStatus::HEARTBEAT_CONNECTED);
  addTargetAndNode(routing,
                   flat::TargetId(21),
                   flat::NodeId(4),
                   flat::NodeType::STORAGE,
                   flat::NodeStatus::HEARTBEAT_CONNECTED);

  addChainTable(routing, flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1)});
  addChainTable(routing, flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(101)});
  addCrEcMapping(routing,
                 flat::CrEcMappingId(1),
                 flat::ChainTableId(1),
                 flat::ChainTableVersion(1),
                 flat::ChainTableId(2),
                 flat::ChainTableVersion(1),
                 /*crGroupSize=*/1,
                 /*dataFragments=*/1,
                 /*parityFragments=*/0);
  // Broken mapping on an unrelated table must be ignored without crashing or affecting table 1.
  addCrEcMapping(routing,
                 flat::CrEcMappingId(99),
                 flat::ChainTableId(99),
                 flat::ChainTableVersion(0),
                 flat::ChainTableId(100),
                 flat::ChainTableVersion(0),
                 /*crGroupSize=*/0,
                 /*dataFragments=*/0,
                 /*parityFragments=*/0);

  const std::vector<flat::ChainId> hddChains{flat::ChainId(1)};
  std::vector<storage::NodeId> nodes = relevantStorageNodes(routing, flat::ChainTableId(1), hddChains);
  std::sort(nodes.begin(), nodes.end());
  EXPECT_EQ(nodes, (std::vector<storage::NodeId>{storage::NodeId(1), storage::NodeId(3)}));
}

TEST(BlobKvPlacement, BuildChainPressureFoldsAvailableTargetsAcrossReplicasAndEcGroup) {
  flat::RoutingInfo routing;
  // Chain 1: CR targets 11 & 12 (12 missing!), EC chains 101 & 102 (102 missing!) -> still measured from {11, 101}.
  addChain(routing, flat::ChainId(1), {flat::TargetId(11), flat::TargetId(12)});
  addChain(routing, flat::ChainId(101), {flat::TargetId(1011)});
  addChain(routing, flat::ChainId(102), {flat::TargetId(1021)});
  // Chain 2: CR target 21 (sampled), unmapped new chain beyond mapping v1 -> measured from {21} (replicas only).
  addChain(routing, flat::ChainId(2), {flat::TargetId(21)});
  // Chain 3: CR target 31 (unsampled!), EC chains 103 & 104 (103 sampled) -> unmeasured (1.0) since zero CR sampled.
  addChain(routing, flat::ChainId(3), {flat::TargetId(31)});
  addChain(routing, flat::ChainId(103), {flat::TargetId(1031)});
  addChain(routing, flat::ChainId(104), {flat::TargetId(1041)});

  addChainTable(routing, flat::ChainTableId(10), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(3)});
  addChainTable(routing,
                flat::ChainTableId(20),
                flat::ChainTableVersion(1),
                {flat::ChainId(101), flat::ChainId(102), flat::ChainId(103), flat::ChainId(104)});
  addCrEcMapping(routing,
                 flat::CrEcMappingId(1),
                 flat::ChainTableId(10),
                 flat::ChainTableVersion(1),
                 flat::ChainTableId(20),
                 flat::ChainTableVersion(1),
                 /*crGroupSize=*/1,
                 /*dataFragments=*/1,
                 /*parityFragments=*/1);

  storage::SpaceInfoRsp report1;
  report1.spaceInfos.push_back(makeDiskReport(100, 50, {flat::TargetId(11)}));    // usage 0.5
  report1.spaceInfos.push_back(makeDiskReport(100, 10, {flat::TargetId(1011)}));  // usage 0.9
  report1.spaceInfos.push_back(makeDiskReport(100, 99, {flat::TargetId(9999)}));  // unknown targetId: ignored.

  storage::SpaceInfoRsp report2;
  report2.spaceInfos.push_back(makeDiskReport(100, 60, {flat::TargetId(21)}));    // usage 0.4
  report2.spaceInfos.push_back(makeDiskReport(100, 30, {flat::TargetId(1031)}));  // usage 0.7

  const std::vector<storage::SpaceInfoRsp> reports{report1, report2};
  const std::vector<flat::ChainId> chainIds{flat::ChainId(1), flat::ChainId(2), flat::ChainId(3), flat::ChainId(4)};

  const ChainPressure pressure = buildChainPressure(routing, flat::ChainTableId(10), chainIds, reports, {});
  ASSERT_EQ(pressure.usageByChain.size(), 4u);
  EXPECT_EQ(pressure.unmeasuredChains, 2u);
  EXPECT_DOUBLE_EQ(pressure.usageByChain[0], 0.9);
  EXPECT_DOUBLE_EQ(pressure.usageByChain[1], 0.4);
  EXPECT_DOUBLE_EQ(pressure.usageByChain[2], kUnmeasuredChainUsage);
  EXPECT_DOUBLE_EQ(pressure.usageByChain[3], kUnmeasuredChainUsage);
}

TEST(BlobKvPlacement, ChooseCandidateWeightsByHeadroomAndSkipsZeroHeadroom) {
  // With low=0.0, emergency=0.90: headrooms are [0.0, 0.10, 0.0, 0.30] -> total 0.40, split at 0.25.
  const std::array<double, kDefaultPlacementCandidateCount> usages{0.92, 0.80, kUnmeasuredChainUsage, 0.60};

  const PlacementChoice pickLow =
      chooseCandidate(usages, /*lowThreshold=*/0.0, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.0);
  EXPECT_EQ(pickLow.candidateIndex, 1u);
  EXPECT_EQ(pickLow.outcome, PlacementOutcome::kBalanced);

  const PlacementChoice pickJustBelowBoundary =
      chooseCandidate(usages, /*lowThreshold=*/0.0, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.249);
  EXPECT_EQ(pickJustBelowBoundary.candidateIndex, 1u);
  EXPECT_EQ(pickJustBelowBoundary.outcome, PlacementOutcome::kBalanced);

  const PlacementChoice pickAboveBoundary =
      chooseCandidate(usages, /*lowThreshold=*/0.0, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.251);
  EXPECT_EQ(pickAboveBoundary.candidateIndex, 3u);
  EXPECT_EQ(pickAboveBoundary.outcome, PlacementOutcome::kBalanced);

  const PlacementChoice pickNearOne =
      chooseCandidate(usages, /*lowThreshold=*/0.0, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.999999);
  EXPECT_EQ(pickNearOne.candidateIndex, 3u);
  EXPECT_EQ(pickNearOne.outcome, PlacementOutcome::kBalanced);

  // Supports 2-candidate and 8-candidate spans up to kMaxPlacementCandidateCount.
  const std::array<double, 2> twoCandidates{0.80, 0.70};
  EXPECT_EQ(chooseCandidate(twoCandidates, /*lowThreshold=*/0.0, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.34)
                .candidateIndex,
            1u);
  const std::array<double, 8> eightCandidates{0.95, 0.95, 0.95, 0.95, 0.95, 0.95, 0.95, 0.50};
  const PlacementChoice pickEighth =
      chooseCandidate(eightCandidates, /*lowThreshold=*/0.0, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.99);
  EXPECT_EQ(pickEighth.candidateIndex, 7u);
  EXPECT_EQ(pickEighth.outcome, PlacementOutcome::kBalanced);
}

TEST(BlobKvPlacement, ChooseCandidateClampsHeadroomBelowLowThresholdAndSupportsStepMode) {
  // All candidates at or below low=0.85 share equal headroom (0.05 each) -> uniform 1/4 split.
  const std::array<double, kDefaultPlacementCandidateCount> allHealthy{0.10, 0.45, 0.70, 0.85};
  EXPECT_EQ(chooseCandidate(allHealthy, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.249)
                .candidateIndex,
            0u);
  EXPECT_EQ(chooseCandidate(allHealthy, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.251)
                .candidateIndex,
            1u);
  EXPECT_EQ(chooseCandidate(allHealthy, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.499)
                .candidateIndex,
            1u);
  EXPECT_EQ(chooseCandidate(allHealthy, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.501)
                .candidateIndex,
            2u);
  EXPECT_EQ(chooseCandidate(allHealthy, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.751)
                .candidateIndex,
            3u);

  // Mixed candidates with low=0.85, emergency=0.90:
  // usages {0.20, 0.88, 0.92, 0.75} -> clamped headrooms [0.05, 0.02, 0.0, 0.05], total 0.12.
  // Normalized splits are at 5/12 (~0.4167) and 7/12 (~0.5833).
  const std::array<double, kDefaultPlacementCandidateCount> mixedUsages{0.20, 0.88, 0.92, 0.75};
  EXPECT_EQ(chooseCandidate(mixedUsages, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.41)
                .candidateIndex,
            0u);
  EXPECT_EQ(chooseCandidate(mixedUsages, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.42)
                .candidateIndex,
            1u);
  EXPECT_EQ(chooseCandidate(mixedUsages, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.59)
                .candidateIndex,
            3u);

  // Degenerate step mode (low == emergency == 0.85, or transient hot-update low > emergency):
  // candidates < 0.85 are chosen uniformly; if all are >= 0.85, picks least-loaded.
  const std::array<double, kDefaultPlacementCandidateCount> stepMixed{0.20, 0.86, 0.84, 0.95};
  EXPECT_EQ(chooseCandidate(stepMixed, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.85, /*unitRandom=*/0.49)
                .candidateIndex,
            0u);
  EXPECT_EQ(chooseCandidate(stepMixed, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.85, /*unitRandom=*/0.51)
                .candidateIndex,
            2u);
  EXPECT_EQ(chooseCandidate(stepMixed, /*lowThreshold=*/0.95, /*emergencyThreshold=*/0.85, /*unitRandom=*/0.51)
                .candidateIndex,
            2u);

  const std::array<double, kDefaultPlacementCandidateCount> stepAllAbove{0.91, 0.86, 0.85, 0.95};
  const PlacementChoice stepFallback =
      chooseCandidate(stepAllAbove, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.85, /*unitRandom=*/0.9);
  EXPECT_EQ(stepFallback.candidateIndex, 2u);
  EXPECT_EQ(stepFallback.outcome, PlacementOutcome::kAllAboveEmergency);
}

TEST(BlobKvPlacement, ChooseCandidateAllAboveEmergencyTakesLeastLoaded) {
  const std::array<double, kDefaultPlacementCandidateCount> exactAndAbove{0.90, 0.99, 0.90, kUnmeasuredChainUsage};
  const PlacementChoice choice1 =
      chooseCandidate(exactAndAbove, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.5);
  EXPECT_EQ(choice1.candidateIndex, 0u);
  EXPECT_EQ(choice1.outcome, PlacementOutcome::kAllAboveEmergency);

  const std::array<double, kDefaultPlacementCandidateCount> allAbove{0.99, 0.96, kUnmeasuredChainUsage, 0.97};
  const PlacementChoice choice2 =
      chooseCandidate(allAbove, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.5);
  EXPECT_EQ(choice2.candidateIndex, 1u);
  EXPECT_EQ(choice2.outcome, PlacementOutcome::kAllAboveEmergency);
}

TEST(BlobKvPlacement, ChooseCandidateGuardsNanInputs) {
  const double nanValue = std::numeric_limits<double>::quiet_NaN();
  const std::array<double, kDefaultPlacementCandidateCount> validUsages{0.70, 0.80, 0.95, 1.0};
  const PlacementChoice nanRandomChoice =
      chooseCandidate(validUsages, /*lowThreshold=*/0.0, /*emergencyThreshold=*/0.90, nanValue);
  EXPECT_EQ(nanRandomChoice.candidateIndex, 0u);
  EXPECT_EQ(nanRandomChoice.outcome, PlacementOutcome::kBalanced);

  const std::array<double, kDefaultPlacementCandidateCount> nanAndValid{nanValue, 0.85, 1.0, 1.0};
  const PlacementChoice nanUsageChoice =
      chooseCandidate(nanAndValid, /*lowThreshold=*/0.85, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.5);
  EXPECT_EQ(nanUsageChoice.candidateIndex, 1u);
  EXPECT_EQ(nanUsageChoice.outcome, PlacementOutcome::kBalanced);

  const PlacementChoice nanLowChoice =
      chooseCandidate(validUsages, nanValue, /*emergencyThreshold=*/0.90, /*unitRandom=*/0.75);
  EXPECT_EQ(nanLowChoice.candidateIndex, 1u);
  EXPECT_EQ(nanLowChoice.outcome, PlacementOutcome::kBalanced);

  const PlacementChoice nanEmergencyChoice =
      chooseCandidate(validUsages, /*lowThreshold=*/0.85, nanValue, /*unitRandom=*/0.5);
  EXPECT_EQ(nanEmergencyChoice.candidateIndex, 0u);
  EXPECT_EQ(nanEmergencyChoice.outcome, PlacementOutcome::kAllAboveEmergency);
}

TEST(BlobKvPlacement, ChainPressureMeetsCoverage) {
  ChainPressure emptyPressure;
  EXPECT_FALSE(emptyPressure.meetsCoverage(0.80));

  ChainPressure allUnmeasured{.usageByChain = std::vector<double>(10, 1.0), .unmeasuredChains = 10};
  EXPECT_FALSE(allUnmeasured.meetsCoverage(0.01));

  ChainPressure eightyPercent{.usageByChain = std::vector<double>(10, 0.5), .unmeasuredChains = 2};
  EXPECT_TRUE(eightyPercent.meetsCoverage(0.80));
  EXPECT_FALSE(eightyPercent.meetsCoverage(0.81));

  // Exact rational 24/30 == 0.80 must pass without IEEE-754 ULP surprise.
  ChainPressure thirtyChains{.usageByChain = std::vector<double>(30, 0.5), .unmeasuredChains = 6};
  EXPECT_TRUE(thirtyChains.meetsCoverage(0.80));
  EXPECT_FALSE(thirtyChains.meetsCoverage(std::numeric_limits<double>::quiet_NaN()));
}

TEST(BlobKvPlacement, EncodeBlobIdBytesMatchesMakeBlobIdHash) {
  const HashV1ChainMapper mapper;
  const std::vector<Uuid> tables{Uuid::from(1, 0), Uuid::from(42, 99), Uuid::random()};
  const std::vector<size_t> chainCounts{1, 7, 100, 27000};
  for (const Uuid &tableId : tables) {
    for (int i = 0; i < 20; ++i) {
      const Uuid chunkUuid = Uuid::random();
      const ChunkId blobId = makeBlobId(tableId, chunkUuid);
      const auto blobBytes = encodeBlobIdBytes(tableId, chunkUuid);
      const std::string_view blobBytesView(blobBytes.data(), blobBytes.size());
      for (const size_t numChains : chainCounts) {
        EXPECT_EQ(mapper.mapBytesToIndex(tableId, blobBytesView, numChains),
                  mapper.mapToIndex(tableId, blobId, numChains));
      }
    }
  }
}

TEST(BlobKvPlacement, ConfigDefaultsAndDerivedHelpers) {
  PlacementConfig config;
  EXPECT_EQ(config.strategy(), PlacementStrategy::Headroom);
  EXPECT_EQ(config.candidate_count(), kDefaultPlacementCandidateCount);
  EXPECT_DOUBLE_EQ(config.low_threshold(), 0.85);
  EXPECT_DOUBLE_EQ(config.emergency_threshold(), 0.90);
  EXPECT_DOUBLE_EQ(config.min_chain_coverage(), 0.80);
  EXPECT_EQ(config.refresh_interval(), 5_min);
  EXPECT_EQ(config.sample_spread(), 10_s);
  EXPECT_TRUE(config.validate().hasValue());

  config.set_strategy(PlacementStrategy::Random);
  EXPECT_EQ(config.strategy(), PlacementStrategy::Random);
  EXPECT_TRUE(config.set_candidate_count(2));
  EXPECT_TRUE(config.set_candidate_count(kMaxPlacementCandidateCount));
  EXPECT_TRUE(config.set_low_threshold(0.0));
  EXPECT_TRUE(config.set_low_threshold(0.90));
  EXPECT_TRUE(config.set_min_chain_coverage(1.0));
  config.set_refresh_interval(1_s);
  EXPECT_TRUE(config.set_sample_spread(Duration::zero()));
  EXPECT_TRUE(config.validate().hasValue());
  EXPECT_EQ(maxPlacementSampleAge(1_s), 30_min);
  EXPECT_EQ(maxPlacementSampleAge(15_min), 45_min);

  EXPECT_FALSE(config.set_candidate_count(1));
  EXPECT_FALSE(config.set_candidate_count(kMaxPlacementCandidateCount + 1));
  EXPECT_FALSE(config.set_refresh_interval(500_ms));
  EXPECT_FALSE(config.set_sample_spread(Duration(std::chrono::seconds(-1))));
  EXPECT_FALSE(config.set_low_threshold(-0.01));
  EXPECT_FALSE(config.set_low_threshold(1.1));
  EXPECT_FALSE(config.set_emergency_threshold(0.0));
  EXPECT_FALSE(config.set_emergency_threshold(1.1));
  EXPECT_FALSE(config.set_min_chain_coverage(0.0));
  EXPECT_FALSE(config.set_min_chain_coverage(1.1));

  // Lowering emergency_threshold alone below default low_threshold (0.85) remains valid and clamps at runtime.
  EXPECT_TRUE(config.set_low_threshold(0.85));
  EXPECT_TRUE(config.set_emergency_threshold(0.80));
  EXPECT_TRUE(config.validate().hasValue());
}

}  // namespace
}  // namespace hf3fs::blob_kv
