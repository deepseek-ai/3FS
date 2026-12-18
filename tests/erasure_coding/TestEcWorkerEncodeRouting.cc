#include <gtest/gtest.h>
#include <utility>
#include <vector>

#include "ec_worker/service/EcWorkerOperatorImpl.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::testing {
namespace {

flat::CrEcMappingInfo makeMapping() {
  flat::CrEcMappingInfo mapping;
  mapping.crEcMappingId = flat::CrEcMappingId(1);
  mapping.crChainTableId = flat::ChainTableId(1);
  mapping.crChainTableVersion = flat::ChainTableVersion(1);
  mapping.ecChainTableId = flat::ChainTableId(2);
  mapping.ecChainTableVersion = flat::ChainTableVersion(1);
  mapping.crGroupSize = 1;
  mapping.encodingArgs.dataFragments = 2;
  mapping.encodingArgs.parityFragments = 1;
  return mapping;
}

void addEcChainTable(flat::RoutingInfo &routingInfo, std::vector<flat::ChainId> chains) {
  flat::ChainTable chainTable;
  chainTable.chainTableId = flat::ChainTableId(2);
  chainTable.chainTableVersion = flat::ChainTableVersion(1);
  chainTable.chains = std::move(chains);
  routingInfo.chainTables[chainTable.chainTableId][chainTable.chainTableVersion] = std::move(chainTable);
}

void addNode(flat::RoutingInfo &routingInfo,
             flat::NodeId nodeId,
             flat::NodeStatus status = flat::NodeStatus::HEARTBEAT_CONNECTED) {
  flat::NodeInfo nodeInfo;
  nodeInfo.app.nodeId = nodeId;
  nodeInfo.type = flat::NodeType::STORAGE;
  nodeInfo.status = status;
  routingInfo.nodes[nodeId] = std::move(nodeInfo);
}

void addTargetToChain(flat::RoutingInfo &routingInfo,
                      flat::ChainId chainId,
                      flat::TargetId targetId,
                      flat::PublicTargetState state,
                      flat::NodeStatus nodeStatus = flat::NodeStatus::HEARTBEAT_CONNECTED) {
  auto &chainInfo = routingInfo.chains[chainId];
  chainInfo.targets.push_back(flat::ChainTargetInfo{.targetId = targetId, .publicState = state});

  flat::TargetInfo targetInfo;
  targetInfo.targetId = targetId;
  targetInfo.publicState = state;
  targetInfo.localState = flat::LocalTargetState::UPTODATE;
  targetInfo.chainId = chainId;
  targetInfo.nodeId = flat::NodeId(static_cast<uint32_t>(targetId.toUnderType()));
  routingInfo.targets[targetId] = targetInfo;
  addNode(routingInfo, *targetInfo.nodeId, nodeStatus);
}

void addChain(flat::RoutingInfo &routingInfo,
              flat::ChainId chainId,
              flat::TargetId targetId,
              flat::PublicTargetState state = flat::PublicTargetState::SERVING,
              flat::NodeStatus nodeStatus = flat::NodeStatus::HEARTBEAT_CONNECTED) {
  auto &chainInfo = routingInfo.chains[chainId];
  chainInfo.chainId = chainId;
  chainInfo.chainVersion = flat::ChainVersion(1);
  addTargetToChain(routingInfo, chainId, targetId, state, nodeStatus);
}

TEST(TestEcWorkerEncodeRouting, EcGroupAvailableWhenAllDestinationChainsServing) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  addEcChainTable(routingInfo,
                  {flat::ChainId(1001),
                   flat::ChainId(1002),
                   flat::ChainId(1003),
                   flat::ChainId(1004),
                   flat::ChainId(1005),
                   flat::ChainId(1006)});
  for (uint32_t idx = 0; idx < 6; ++idx) {
    addChain(routingInfo, flat::ChainId(1001 + idx), flat::TargetId(2001 + idx));
  }

  EXPECT_TRUE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
  EXPECT_TRUE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 1));
}

TEST(TestEcWorkerEncodeRouting, EcGroupUnavailableWhenDestinationChainHasNoServingTarget) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  addEcChainTable(routingInfo,
                  {flat::ChainId(1001),
                   flat::ChainId(1002),
                   flat::ChainId(1003),
                   flat::ChainId(1004),
                   flat::ChainId(1005),
                   flat::ChainId(1006)});
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  addChain(routingInfo, flat::ChainId(1002), flat::TargetId(2002), flat::PublicTargetState::OFFLINE);
  addChain(routingInfo, flat::ChainId(1003), flat::TargetId(2003));
  addChain(routingInfo, flat::ChainId(1004), flat::TargetId(2004));
  addChain(routingInfo, flat::ChainId(1005), flat::TargetId(2005));
  addChain(routingInfo, flat::ChainId(1006), flat::TargetId(2006));

  EXPECT_FALSE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
  EXPECT_TRUE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 1));
}

TEST(TestEcWorkerEncodeRouting, EcGroupAvailableWhenDestinationChainHasOfflineTail) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  for (uint32_t idx = 0; idx < 3; ++idx) {
    addChain(routingInfo, flat::ChainId(1001 + idx), flat::TargetId(2001 + idx));
  }
  addTargetToChain(routingInfo,
                   flat::ChainId(1002),
                   flat::TargetId(3002),
                   flat::PublicTargetState::OFFLINE,
                   flat::NodeStatus::HEARTBEAT_FAILED);

  EXPECT_TRUE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
}

TEST(TestEcWorkerEncodeRouting, EcGroupAvailableWhenServingDestinationTargetNodeIsNotConnected) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  for (uint32_t idx = 0; idx < 3; ++idx) {
    addChain(routingInfo, flat::ChainId(1001 + idx), flat::TargetId(2001 + idx));
  }
  addTargetToChain(routingInfo,
                   flat::ChainId(1002),
                   flat::TargetId(3002),
                   flat::PublicTargetState::SERVING,
                   flat::NodeStatus::HEARTBEAT_FAILED);

  EXPECT_TRUE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
}

TEST(TestEcWorkerEncodeRouting, EcGroupAvailableWhenDestinationChainHasOfflineHead) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  for (uint32_t idx = 0; idx < 3; ++idx) {
    addChain(routingInfo, flat::ChainId(1001 + idx), flat::TargetId(2001 + idx));
  }
  routingInfo.chains[flat::ChainId(1002)].targets.front().publicState = flat::PublicTargetState::OFFLINE;
  routingInfo.targets[flat::TargetId(2002)].publicState = flat::PublicTargetState::OFFLINE;
  addTargetToChain(routingInfo, flat::ChainId(1002), flat::TargetId(3002), flat::PublicTargetState::SERVING);

  EXPECT_TRUE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
}

TEST(TestEcWorkerEncodeRouting, EcGroupUnavailableWhenDestinationTargetMetadataIsMissing) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  for (uint32_t idx = 0; idx < 3; ++idx) {
    addChain(routingInfo, flat::ChainId(1001 + idx), flat::TargetId(2001 + idx));
  }
  routingInfo.targets.erase(flat::TargetId(2002));

  EXPECT_FALSE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
}

TEST(TestEcWorkerEncodeRouting, EcGroupUnavailableWhenDestinationTargetInfoIsNotServing) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  for (uint32_t idx = 0; idx < 3; ++idx) {
    addChain(routingInfo, flat::ChainId(1001 + idx), flat::TargetId(2001 + idx));
  }
  routingInfo.targets[flat::TargetId(2002)].publicState = flat::PublicTargetState::OFFLINE;

  EXPECT_FALSE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
}

TEST(TestEcWorkerEncodeRouting, MissingOrUndersizedEcChainTableIsUnavailable) {
  auto mapping = makeMapping();
  flat::RoutingInfo routingInfo;
  EXPECT_FALSE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));

  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002)});
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  addChain(routingInfo, flat::ChainId(1002), flat::TargetId(2002));

  EXPECT_FALSE(ec_worker::server::ecEncodeTargetChainsAvailable(routingInfo, mapping, 0));
}

TEST(TestEcWorkerEncodeRouting, SourceChainAvailableWhenOneTargetIsOffline) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  addTargetToChain(routingInfo,
                   flat::ChainId(1001),
                   flat::TargetId(2002),
                   flat::PublicTargetState::OFFLINE,
                   flat::NodeStatus::HEARTBEAT_FAILED);

  // The surviving replica can serve both the conversion read and the commit, so an offline
  // spare target must not exclude the chain from conversion.
  EXPECT_TRUE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

TEST(TestEcWorkerEncodeRouting, SourceChainAvailableWhenOneTargetNodeIsNotConnected) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  addTargetToChain(routingInfo,
                   flat::ChainId(1001),
                   flat::TargetId(2002),
                   flat::PublicTargetState::SERVING,
                   flat::NodeStatus::HEARTBEAT_FAILED);

  EXPECT_TRUE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

TEST(TestEcWorkerEncodeRouting, SourceChainUnavailableWhenNoTargetIsUsable) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001), flat::PublicTargetState::OFFLINE);
  addTargetToChain(routingInfo,
                   flat::ChainId(1001),
                   flat::TargetId(2002),
                   flat::PublicTargetState::SERVING,
                   flat::NodeStatus::HEARTBEAT_FAILED);

  EXPECT_FALSE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

TEST(TestEcWorkerEncodeRouting, SourceChainUnavailableWhenOnlyTargetNodeIsNotConnected) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo,
           flat::ChainId(1001),
           flat::TargetId(2001),
           flat::PublicTargetState::SERVING,
           flat::NodeStatus::HEARTBEAT_FAILED);

  EXPECT_FALSE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

TEST(TestEcWorkerEncodeRouting, SourceChainUnavailableWhenChainHasNoTargets) {
  flat::RoutingInfo routingInfo;
  routingInfo.chains[flat::ChainId(1001)].chainId = flat::ChainId(1001);

  EXPECT_FALSE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

TEST(TestEcWorkerEncodeRouting, SourceChainAvailableWhenAllTargetsAndNodesAreHealthy) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));

  EXPECT_TRUE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

TEST(TestEcWorkerEncodeRouting, SourceChainUnavailableWhenServingTargetMetadataIsMissing) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  routingInfo.targets.erase(flat::TargetId(2001));

  EXPECT_FALSE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

TEST(TestEcWorkerEncodeRouting, SourceChainUnavailableWhenServingTargetNodeIdIsMissing) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  routingInfo.targets[flat::TargetId(2001)].nodeId.reset();

  EXPECT_FALSE(ec_worker::server::ecEncodeSourceChainAvailable(routingInfo, flat::ChainId(1001)));
}

storage::client::blob::GcInfo makeGcInfo() {
  storage::client::blob::GcInfo gcInfo;
  gcInfo.ecTableId = flat::ChainTableId(2);
  gcInfo.ecTableVersion = flat::ChainTableVersion(1);
  gcInfo.ecChainStart = 1;
  gcInfo.ecChainCnt = 2;
  gcInfo.started = true;
  return gcInfo;
}

TEST(TestEcWorkerEncodeRouting, GcRunsWhenCrAndEcChainsServing) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1), flat::TargetId(1));
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001), flat::PublicTargetState::OFFLINE);
  addChain(routingInfo, flat::ChainId(1002), flat::TargetId(2002));
  addChain(routingInfo, flat::ChainId(1003), flat::TargetId(2003));
  // An offline tail does not stop the chain from serving.
  addTargetToChain(routingInfo, flat::ChainId(1003), flat::TargetId(2004), flat::PublicTargetState::OFFLINE);

  // Fragments live on 1002 and 1003 only; 1001 is outside the blob's EC chains.
  EXPECT_EQ(ec_worker::server::getUnservingGcChain(routingInfo, flat::ChainId(1), makeGcInfo()), std::nullopt);
}

TEST(TestEcWorkerEncodeRouting, GcSkippedWhenEcChainNotServing) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1), flat::TargetId(1));
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  addChain(routingInfo, flat::ChainId(1002), flat::TargetId(2002));
  // A rebuilding EC chain has only a not-yet-serving target.
  addChain(routingInfo, flat::ChainId(1003), flat::TargetId(2003), flat::PublicTargetState::SYNCING);

  EXPECT_EQ(ec_worker::server::getUnservingGcChain(routingInfo, flat::ChainId(1), makeGcInfo()), flat::ChainId(1003));
}

TEST(TestEcWorkerEncodeRouting, GcSkippedWhenCrChainNotServing) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1), flat::TargetId(1), flat::PublicTargetState::OFFLINE);
  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  addChain(routingInfo, flat::ChainId(1001), flat::TargetId(2001));
  addChain(routingInfo, flat::ChainId(1002), flat::TargetId(2002));
  addChain(routingInfo, flat::ChainId(1003), flat::TargetId(2003));

  EXPECT_EQ(ec_worker::server::getUnservingGcChain(routingInfo, flat::ChainId(1), makeGcInfo()), flat::ChainId(1));
}

TEST(TestEcWorkerEncodeRouting, GcSkippedWhenEcChainsUnresolvable) {
  flat::RoutingInfo routingInfo;
  addChain(routingInfo, flat::ChainId(1), flat::TargetId(1));
  // EC chain table missing, or a fragment chain missing from routing.
  EXPECT_EQ(ec_worker::server::getUnservingGcChain(routingInfo, flat::ChainId(1), makeGcInfo()), flat::ChainId(0));

  addEcChainTable(routingInfo, {flat::ChainId(1001), flat::ChainId(1002), flat::ChainId(1003)});
  addChain(routingInfo, flat::ChainId(1002), flat::TargetId(2002));
  EXPECT_EQ(ec_worker::server::getUnservingGcChain(routingInfo, flat::ChainId(1), makeGcInfo()), flat::ChainId(1003));
}

TEST(TestEcWorkerEncodeRouting, ConvertMappingEnabled) {
  // empty list: no mapping enabled
  EXPECT_FALSE(ec_worker::server::ecConvertMappingEnabled({}, flat::CrEcMappingId(1)));
  EXPECT_FALSE(ec_worker::server::ecConvertMappingEnabled({}, flat::CrEcMappingId(42)));

  // non-empty list: only listed mappings enabled
  std::vector<uint32_t> ids{1, 3};
  EXPECT_TRUE(ec_worker::server::ecConvertMappingEnabled(ids, flat::CrEcMappingId(1)));
  EXPECT_FALSE(ec_worker::server::ecConvertMappingEnabled(ids, flat::CrEcMappingId(2)));
  EXPECT_TRUE(ec_worker::server::ecConvertMappingEnabled(ids, flat::CrEcMappingId(3)));
  EXPECT_FALSE(ec_worker::server::ecConvertMappingEnabled(ids, flat::CrEcMappingId(42)));
}

}  // namespace
}  // namespace hf3fs::testing
