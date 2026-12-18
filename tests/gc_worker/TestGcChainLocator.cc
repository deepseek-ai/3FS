#include <algorithm>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/mgmtd/RoutingInfo.h"
#include "client/storage/StorageClient.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/ChainInfo.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/ChainTargetInfo.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/NodeInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/mgmtd/TargetInfo.h"
#include "fbs/storage/Common.h"
#include "gc_worker/service/GcChainLocator.h"
#include "gc_worker/service/GcWorkerConfig.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::gc_worker::server {
namespace {

/// Helper: build a chainTableToTables map from a list of ChainTableIds.
/// Each ID gets a dummy table name "table_{id}" so tests that only care about
/// chain table membership (not table names) can use a concise syntax.
robin_hood::unordered_map<flat::ChainTableId, std::vector<String>> makeChainTableMap(
    std::initializer_list<flat::ChainTableId> ids) {
  robin_hood::unordered_map<flat::ChainTableId, std::vector<String>> m;
  for (auto id : ids) {
    m[id] = {fmt::format("table_{}", id.toUnderType())};
  }
  return m;
}

// ---------------------------------------------------------------------------
// Minimal mock MgmtdClient that wraps flat::RoutingInfo for getRoutingInfo().
// For methods that take const flat::RoutingInfo& directly we don't need a mock client.
// ---------------------------------------------------------------------------

// Minimal mock StorageClient that supports querySpaceInfo.
class MockStorageClient final : public storage::client::StorageClient {
 public:
  using ReadIO = storage::client::ReadIO;
  using WriteIO = storage::client::WriteIO;
  using ReadOptions = storage::client::ReadOptions;
  using WriteOptions = storage::client::WriteOptions;
  using QueryLastChunkOp = storage::client::QueryLastChunkOp;
  using RemoveChunksOp = storage::client::RemoveChunksOp;
  using TruncateChunkOp = storage::client::TruncateChunkOp;
  using ListChunksOp = storage::client::ListChunksOp;
  using CopyIO = storage::client::CopyIO;
  using SpaceInfoRsp = storage::SpaceInfoRsp;
  using NodeId = storage::NodeId;
  using ChainId = storage::ChainId;
  using ChunkId = storage::ChunkId;
  using TargetId = storage::TargetId;
  using CreateTargetRsp = storage::CreateTargetRsp;
  using CreateTargetReq = storage::CreateTargetReq;
  using OfflineTargetRsp = storage::OfflineTargetRsp;
  using OfflineTargetReq = storage::OfflineTargetReq;
  using RemoveTargetRsp = storage::RemoveTargetRsp;
  using RemoveTargetReq = storage::RemoveTargetReq;
  using QueryTargetsRsp = storage::QueryTargetsRsp;
  using QueryTargetsReq = storage::QueryTargetsReq;
  using EnableTargetRsp = storage::EnableTargetRsp;
  using EnableTargetReq = storage::EnableTargetReq;
  using QueryChunkRsp = storage::QueryChunkRsp;
  using QueryChunkReq = storage::QueryChunkReq;
  using ChunkMetaVector = storage::ChunkMetaVector;

  MockStorageClient() = default;
  ~MockStorageClient() final = default;

  auto getMgmtdClient() -> hf3fs::client::ICommonMgmtdClient & final { std::abort(); }

  auto batchRead(std::span<ReadIO>,
                 const flat::UserInfo &,
                 const ReadOptions &,
                 std::vector<ReadIO *> *) -> CoTryTask<Void> final {
    co_return Void{};
  }
  auto batchWrite(std::span<WriteIO>,
                  const flat::UserInfo &,
                  const WriteOptions &,
                  std::vector<WriteIO *> *) -> CoTryTask<Void> final {
    co_return Void{};
  }
  auto read(ReadIO &, const flat::UserInfo &, const ReadOptions &) -> CoTryTask<Void> final { co_return Void{}; }
  auto write(WriteIO &, const flat::UserInfo &, const WriteOptions &) -> CoTryTask<Void> final { co_return Void{}; }
  auto queryLastChunk(std::span<QueryLastChunkOp>,
                      const flat::UserInfo &,
                      const ReadOptions &,
                      std::vector<QueryLastChunkOp *> *) -> CoTryTask<Void> final {
    co_return Void{};
  }
  auto removeChunks(std::span<RemoveChunksOp>,
                    const flat::UserInfo &,
                    const WriteOptions &,
                    std::vector<RemoveChunksOp *> *) -> CoTryTask<Void> final {
    co_return Void{};
  }
  auto truncateChunks(std::span<TruncateChunkOp>,
                      const flat::UserInfo &,
                      const WriteOptions &,
                      std::vector<TruncateChunkOp *> *) -> CoTryTask<Void> final {
    co_return Void{};
  }
  auto listChunks(std::span<ListChunksOp>,
                  const flat::UserInfo &,
                  const ReadOptions &,
                  std::vector<ListChunksOp *> *) -> CoTryTask<Void> final {
    co_return Void{};
  }
  auto batchCopy(std::span<CopyIO>,
                 const flat::UserInfo &,
                 const WriteOptions &,
                 std::vector<CopyIO *> *) -> CoTryTask<Void> final {
    co_return Void{};
  }
  auto createTarget(NodeId, const CreateTargetReq &) -> CoTryTask<CreateTargetRsp> final {
    co_return CreateTargetRsp{};
  }
  auto offlineTarget(NodeId, const OfflineTargetReq &) -> CoTryTask<OfflineTargetRsp> final {
    co_return OfflineTargetRsp{};
  }
  auto removeTarget(NodeId, const RemoveTargetReq &) -> CoTryTask<RemoveTargetRsp> final {
    co_return RemoveTargetRsp{};
  }
  auto queryTargets(NodeId, const QueryTargetsReq &) -> CoTryTask<QueryTargetsRsp> final {
    co_return QueryTargetsRsp{};
  }
  auto enableTarget(NodeId, const EnableTargetReq &) -> CoTryTask<EnableTargetRsp> final {
    co_return EnableTargetRsp{};
  }
  auto queryChunk(const QueryChunkReq &) -> CoTryTask<std::vector<Result<QueryChunkRsp>>> final {
    co_return std::vector<Result<QueryChunkRsp>>{};
  }
  auto getAllChunkMetadata(const ChainId &, const TargetId &, ChunkId, uint32_t, std::optional<ChunkId> *nextBegin)
      -> CoTryTask<ChunkMetaVector> final {
    if (nextBegin) nextBegin->reset();
    co_return ChunkMetaVector{};
  }

  auto querySpaceInfo(NodeId nodeId) -> CoTryTask<SpaceInfoRsp> final {
    if (querySpaceInfoHandler_) {
      co_return querySpaceInfoHandler_(nodeId);
    }
    co_return SpaceInfoRsp{};
  }

  std::function<Result<SpaceInfoRsp>(NodeId)> querySpaceInfoHandler_;
};

// ---------------------------------------------------------------------------
// Helpers to build RoutingInfo for tests.
// ---------------------------------------------------------------------------

struct RoutingInfoBuilder {
  std::shared_ptr<flat::RoutingInfo> ri = std::make_shared<flat::RoutingInfo>();

  RoutingInfoBuilder &addStorageNode(flat::NodeId nodeId, const String &hostname) {
    flat::NodeInfo node;
    node.app.nodeId = nodeId;
    node.app.hostname = hostname;
    node.type = flat::NodeType::STORAGE;
    node.status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    ri->nodes[nodeId] = node;
    return *this;
  }

  RoutingInfoBuilder &addTarget(flat::TargetId targetId,
                                flat::ChainId chainId,
                                flat::NodeId nodeId,
                                flat::PublicTargetState state = flat::PublicTargetState::SERVING,
                                flat::LocalTargetState localState = flat::LocalTargetState::UPTODATE) {
    flat::TargetInfo ti;
    ti.targetId = targetId;
    ti.chainId = chainId;
    ti.nodeId = nodeId;
    ti.publicState = state;
    ti.localState = localState;
    ri->targets[targetId] = ti;
    return *this;
  }

  RoutingInfoBuilder &addChain(flat::ChainId chainId,
                               std::vector<std::pair<flat::TargetId, flat::PublicTargetState>> targets) {
    flat::ChainInfo ci;
    ci.chainId = chainId;
    ci.chainVersion = flat::ChainVersion(1);
    for (auto &[tid, state] : targets) {
      flat::ChainTargetInfo cti;
      cti.targetId = tid;
      cti.publicState = state;
      ci.targets.push_back(cti);
    }
    ri->chains[chainId] = ci;
    return *this;
  }

  RoutingInfoBuilder &addChainTable(flat::ChainTableId tableId,
                                    flat::ChainTableVersion version,
                                    std::vector<flat::ChainId> chains) {
    flat::ChainTable ct;
    ct.chainTableId = tableId;
    ct.chainTableVersion = version;
    ct.chains = std::move(chains);
    ri->chainTables[tableId][version] = ct;
    return *this;
  }

  RoutingInfoBuilder &addCrEcMapping(flat::CrEcMappingId mappingId,
                                     flat::ChainTableId crTableId,
                                     flat::ChainTableVersion crVersion,
                                     flat::ChainTableId ecTableId,
                                     flat::ChainTableVersion ecVersion,
                                     uint32_t dataFragments = 0,
                                     uint32_t parityFragments = 0) {
    flat::CrEcMappingInfo mapping;
    mapping.crEcMappingId = mappingId;
    mapping.crChainTableId = crTableId;
    mapping.crChainTableVersion = crVersion;
    mapping.ecChainTableId = ecTableId;
    mapping.ecChainTableVersion = ecVersion;
    mapping.encodingArgs.dataFragments = dataFragments;
    mapping.encodingArgs.parityFragments = parityFragments;
    ri->crEcMappings[mappingId] = mapping;
    return *this;
  }

  /// Convenience: create a chain table containing ALL chains added so far.
  RoutingInfoBuilder &addDefaultChainTable(flat::ChainTableId tableId = flat::ChainTableId(1),
                                           flat::ChainTableVersion version = flat::ChainTableVersion(1)) {
    std::vector<flat::ChainId> allChains;
    for (const auto &[chainId, _] : ri->chains) {
      allChains.push_back(chainId);
    }
    return addChainTable(tableId, version, std::move(allChains));
  }

  flat::RoutingInfo &build() { return *ri; }
};

// ===========================================================================
// getLocalHeadChains tests
// ===========================================================================

class GetLocalHeadChainsTest : public ::testing::Test {
 protected:
  String hostname_{"test-host"};
};

TEST_F(GetLocalHeadChainsTest, BasicSingleChain) {
  // One local storage node, one chain with head target on local node.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addDefaultChainTable();

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(builder.build());
  ASSERT_EQ(chains.size(), 1u);
  EXPECT_EQ(chains[0], flat::ChainId(1));
}

TEST_F(GetLocalHeadChainsTest, MultipleChainsSomeLocal) {
  // Two chains: chain 1 head on local node, chain 2 head on remote node.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addStorageNode(flat::NodeId(2), "remote-host")
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(201), flat::ChainId(2), flat::NodeId(2))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(201), flat::PublicTargetState::SERVING}})
                     .addDefaultChainTable();

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(builder.build());
  ASSERT_EQ(chains.size(), 1u);
  EXPECT_EQ(chains[0], flat::ChainId(1));
}

TEST_F(GetLocalHeadChainsTest, ReplicatedChainHashDeterminesOwner) {
  // Chain with 2 UPTODATE targets on different nodes.
  // GC owner is the node whose hash(targetId, nodeId) is highest.
  // Both nodes are valid; ownership depends on hash outcome.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addStorageNode(flat::NodeId(2), "remote-host")
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(1), flat::NodeId(2))
                     .addChain(flat::ChainId(1),
                               {{flat::TargetId(101), flat::PublicTargetState::SERVING},
                                {flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addDefaultChainTable();

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(builder.build());
  // With hash-based selection, one of the two nodes wins.
  // We just verify the result is 0 or 1 — not both.
  EXPECT_LE(chains.size(), 1u);
}

TEST_F(GetLocalHeadChainsTest, NonUptodateTargetNotConsidered) {
  // Local target is ONLINE (not UPTODATE) -> should NOT be considered for GC ownership.
  // Remote target is UPTODATE -> remote node wins.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addStorageNode(flat::NodeId(2), "remote-host")
                     .addTarget(flat::TargetId(101),
                                flat::ChainId(1),
                                flat::NodeId(1),
                                flat::PublicTargetState::SERVING,
                                flat::LocalTargetState::ONLINE)
                     .addTarget(flat::TargetId(102), flat::ChainId(1), flat::NodeId(2))
                     .addChain(flat::ChainId(1),
                               {{flat::TargetId(101), flat::PublicTargetState::SERVING},
                                {flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addDefaultChainTable();

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(builder.build());
  EXPECT_TRUE(chains.empty());
}

TEST_F(GetLocalHeadChainsTest, NoLocalStorageNodes) {
  // No local storage nodes -> empty result.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), "other-host")
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addDefaultChainTable();

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(builder.build());
  EXPECT_TRUE(chains.empty());
}

TEST_F(GetLocalHeadChainsTest, EmptyChainSkipped) {
  // Chain with no targets -> skipped.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addChain(flat::ChainId(1), {})
                     .addDefaultChainTable();

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(builder.build());
  EXPECT_TRUE(chains.empty());
}

TEST_F(GetLocalHeadChainsTest, DisconnectedNodeSkipped) {
  // Storage node exists but status is not HEARTBEAT_CONNECTED -> not "local".
  flat::RoutingInfo ri;
  flat::NodeInfo node;
  node.app.nodeId = flat::NodeId(1);
  node.app.hostname = hostname_;
  node.type = flat::NodeType::STORAGE;
  node.status = flat::NodeStatus::HEARTBEAT_FAILED;
  ri.nodes[flat::NodeId(1)] = node;

  flat::TargetInfo ti;
  ti.targetId = flat::TargetId(101);
  ti.chainId = flat::ChainId(1);
  ti.nodeId = flat::NodeId(1);
  ri.targets[flat::TargetId(101)] = ti;

  flat::ChainInfo ci;
  ci.chainId = flat::ChainId(1);
  ci.targets.push_back(
      flat::ChainTargetInfo{.targetId = flat::TargetId(101), .publicState = flat::PublicTargetState::SERVING});
  ri.chains[flat::ChainId(1)] = ci;

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(ri);
  EXPECT_TRUE(chains.empty());
}

TEST_F(GetLocalHeadChainsTest, TargetWithNoNodeIdSkipped) {
  // Target without nodeId set -> skipped.
  flat::RoutingInfo ri;
  flat::NodeInfo node;
  node.app.nodeId = flat::NodeId(1);
  node.app.hostname = hostname_;
  node.type = flat::NodeType::STORAGE;
  node.status = flat::NodeStatus::HEARTBEAT_CONNECTED;
  ri.nodes[flat::NodeId(1)] = node;

  flat::TargetInfo ti;
  ti.targetId = flat::TargetId(101);
  ti.chainId = flat::ChainId(1);
  // nodeId not set (std::nullopt)
  ri.targets[flat::TargetId(101)] = ti;

  flat::ChainInfo ci;
  ci.chainId = flat::ChainId(1);
  ci.targets.push_back(
      flat::ChainTargetInfo{.targetId = flat::TargetId(101), .publicState = flat::PublicTargetState::SERVING});
  ri.chains[flat::ChainId(1)] = ci;

  flat::ChainTable ct;
  ct.chainTableId = flat::ChainTableId(1);
  ct.chainTableVersion = flat::ChainTableVersion(1);
  ct.chains = {flat::ChainId(1)};
  ri.chainTables[flat::ChainTableId(1)][flat::ChainTableVersion(1)] = ct;

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  auto chains = locator.getLocalHeadChains(ri);
  EXPECT_TRUE(chains.empty());
}

TEST_F(GetLocalHeadChainsTest, DiscoversUnconfiguredHistoricalAndUnassignedCrChains) {
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addStorageNode(flat::NodeId(2), "remote-host")
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
                     .addTarget(flat::TargetId(103), flat::ChainId(3), flat::NodeId(1))
                     .addTarget(flat::TargetId(104), flat::ChainId(4), flat::NodeId(1))
                     .addTarget(flat::TargetId(105), flat::ChainId(5), flat::NodeId(2))
                     .addTarget(flat::TargetId(106),
                                flat::ChainId(6),
                                flat::NodeId(1),
                                flat::PublicTargetState::SERVING,
                                flat::LocalTargetState::ONLINE)
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(3), {{flat::TargetId(103), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(4), {{flat::TargetId(104), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(5), {{flat::TargetId(105), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(6), {{flat::TargetId(106), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(10), flat::ChainTableVersion(1), {flat::ChainId(1)})
                     .addChainTable(flat::ChainTableId(20), flat::ChainTableVersion(1), {flat::ChainId(2)})
                     .addChainTable(flat::ChainTableId(20), flat::ChainTableVersion(2), {flat::ChainId(5)})
                     .addChainTable(flat::ChainTableId(30), flat::ChainTableVersion(1), {flat::ChainId(4)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(10),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(30),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0);

  for (bool configured : {false, true}) {
    SCOPED_TRACE(configured);
    auto tableMap = configured ? makeChainTableMap({flat::ChainTableId(10)}) : makeChainTableMap({});
    GcChainLocator locator(nullptr, hostname_, std::move(tableMap));
    auto chains = locator.getLocalHeadChains(builder.build());
    std::sort(chains.begin(), chains.end());
    EXPECT_EQ(chains, (std::vector<flat::ChainId>{flat::ChainId(1), flat::ChainId(2), flat::ChainId(3)}));
  }
}

// ===========================================================================
// computeCapacityLimits tests
// ===========================================================================

/// Helper: extract a ChainId → capacityLimit map from GcDiskStatus results.
/// This mirrors what the old per-target API tested, but at the chain level.
robin_hood::unordered_map<flat::ChainId, uint64_t> extractChainCapacities(
    const std::vector<gc_worker::GcDiskStatus> &diskStatuses) {
  robin_hood::unordered_map<flat::ChainId, uint64_t> result;
  for (const auto &ds : diskStatuses) {
    for (const auto &summary : ds.chains) {
      if (summary.capacityLimit > 0) {
        result[summary.chainId] = summary.capacityLimit;
      }
    }
  }
  return result;
}

/// Helper: invoke computeCapacityLimits with the new API (no DiskSnapshot, no localHeadChainSet).
/// All chains are treated as non-local-head (empty set) since tests only care about capacity values.
robin_hood::unordered_map<flat::ChainId, uint64_t> runComputeCapacityLimits(
    const String &hostname,
    robin_hood::unordered_map<flat::ChainTableId, std::vector<String>> chainTableToTables,
    flat::RoutingInfo &ri,
    MockStorageClient &storageClient,
    const std::map<std::string, double> &ratios = {},
    uint64_t diskCapacityOverride = 0) {
  return folly::coro::blockingWait([&]() -> CoTask<robin_hood::unordered_map<flat::ChainId, uint64_t>> {
    GcChainLocator locator(nullptr, hostname, std::move(chainTableToTables));
    robin_hood::unordered_set<flat::ChainId> emptyHeadSet;
    auto diskStatuses = co_await locator.computeCapacityLimits(ri,
                                                               storageClient,
                                                               emptyHeadSet,
                                                               locator.buildChainToTableMap(ri),
                                                               ratios,
                                                               diskCapacityOverride);
    co_return extractChainCapacities(diskStatuses);
  }());
}

class ComputeCapacityLimitsTest : public ::testing::Test {
 protected:
  String hostname_{"test-host"};
  MockStorageClient storageClient_;
};

TEST_F(ComputeCapacityLimitsTest, SingleNodeSingleDiskSingleTarget) {
  // One local storage node, one disk with 1 CR target, EC mapping with k=1 m=0 (no parity overhead).
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
                     .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId nodeId) -> Result<storage::SpaceInfoRsp> {
    EXPECT_EQ(nodeId, storage::NodeId(flat::NodeId(1)));
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 1000000;
    si.targetIds = {flat::TargetId(101)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  ASSERT_EQ(result.size(), 1u);
  EXPECT_EQ(result[flat::ChainId(1)], 1000000u);
}

TEST_F(ComputeCapacityLimitsTest, SingleDiskMultipleCrTargets) {
  // 4 CR targets on one disk, EC mapping with k=1 m=0 (no parity overhead).
  // capacity = 4'000'000 / 4 = 1'000'000 per target.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
                     .addTarget(flat::TargetId(103), flat::ChainId(3), flat::NodeId(1))
                     .addTarget(flat::TargetId(104), flat::ChainId(4), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(3), {{flat::TargetId(103), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(4), {{flat::TargetId(104), flat::PublicTargetState::SERVING}})
                     .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
                     .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(1),
                                    flat::ChainTableVersion(1),
                                    {flat::ChainId(1), flat::ChainId(2), flat::ChainId(3), flat::ChainId(4)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 4000000;
    si.targetIds = {flat::TargetId(101), flat::TargetId(102), flat::TargetId(103), flat::TargetId(104)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  ASSERT_EQ(result.size(), 4u);
  for (uint32_t i = 1; i <= 4; i++) {
    EXPECT_EQ(result[flat::ChainId(i)], 1000000u);  // 4'000'000 / 4
  }
}

TEST_F(ComputeCapacityLimitsTest, MultipleDisks) {
  // 2 disks: disk 1 has 2 CR targets, disk 2 has 1 CR target.
  // EC mapping with k=1 m=0 (no parity overhead).
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
                     .addTarget(flat::TargetId(201), flat::ChainId(3), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(3), {{flat::TargetId(201), flat::PublicTargetState::SERVING}})
                     .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
                     .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(1),
                                    flat::ChainTableVersion(1),
                                    {flat::ChainId(1), flat::ChainId(2), flat::ChainId(3)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    // Disk 1: 2 targets
    storage::SpaceInfo si1;
    si1.capacity = 2000000;
    si1.targetIds = {flat::TargetId(101), flat::TargetId(102)};
    rsp.spaceInfos.push_back(si1);
    // Disk 2: 1 target
    storage::SpaceInfo si2;
    si2.capacity = 3000000;
    si2.targetIds = {flat::TargetId(201)};
    rsp.spaceInfos.push_back(si2);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  ASSERT_EQ(result.size(), 3u);
  EXPECT_EQ(result[flat::ChainId(1)], 1000000u);  // 2'000'000 / 2
  EXPECT_EQ(result[flat::ChainId(2)], 1000000u);
  EXPECT_EQ(result[flat::ChainId(3)], 3000000u);  // 3'000'000 / 1
}

TEST_F(ComputeCapacityLimitsTest, EcTargetsExcludedFromCapacityDivision) {
  // Setup: 1 disk with 2 CR targets + 3 EC targets, EC config k=4 m=2.
  // EC targets belong to chain table 2 (EC), mapped via crEcMapping.
  // Capacity should be divided by 2 (CR targets only), then scaled by k/(k+m) = 4/6.

  // CR chains: chain 1, 2 with targets 101, 102 on node 1
  // EC chains: chain 11, 12, 13 with targets 201, 202, 203 on node 1
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          // CR targets
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
          .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
          // EC targets
          .addTarget(flat::TargetId(201), flat::ChainId(11), flat::NodeId(1))
          .addTarget(flat::TargetId(202), flat::ChainId(12), flat::NodeId(1))
          .addTarget(flat::TargetId(203), flat::ChainId(13), flat::NodeId(1))
          .addChain(flat::ChainId(11), {{flat::TargetId(201), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(12), {{flat::TargetId(202), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(13), {{flat::TargetId(203), flat::PublicTargetState::SERVING}})
          // Chain tables
          .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(2)})
          .addChainTable(flat::ChainTableId(2),
                         flat::ChainTableVersion(1),
                         {flat::ChainId(11), flat::ChainId(12), flat::ChainId(13)})
          // CrEcMapping: table 1 (CR) <-> table 2 (EC), k=4, m=2
          .addCrEcMapping(flat::CrEcMappingId(1),
                          flat::ChainTableId(1),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          4,
                          2);

  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 12000000;
    // All 5 targets on same disk
    si.targetIds = {flat::TargetId(101),
                    flat::TargetId(102),
                    flat::TargetId(201),
                    flat::TargetId(202),
                    flat::TargetId(203)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  // Only CR targets should appear in result.
  // perCrTargetCapacity = 12'000'000 / 2 = 6'000'000, then scaled by 4/6 = 4'000'000.
  ASSERT_EQ(result.size(), 2u);
  EXPECT_EQ(result[flat::ChainId(1)], 4000000u);
  EXPECT_EQ(result[flat::ChainId(2)], 4000000u);
  // EC targets should NOT appear.
  EXPECT_EQ(result.count(flat::ChainId(11)), 0u);
  EXPECT_EQ(result.count(flat::ChainId(12)), 0u);
  EXPECT_EQ(result.count(flat::ChainId(13)), 0u);
}

TEST_F(ComputeCapacityLimitsTest, AllEcTargetsDiskSkipped) {
  // Disk has only EC targets -> should be skipped entirely.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(201), flat::ChainId(11), flat::NodeId(1))
                     .addChain(flat::ChainId(11), {{flat::TargetId(201), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(11)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1));

  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 5000000;
    si.targetIds = {flat::TargetId(201)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  EXPECT_TRUE(result.empty());
}

TEST_F(ComputeCapacityLimitsTest, NoRoutedTargetsReturnsEmpty) {
  // Targets reported by disk space but absent from routing info are not scanned.
  auto builder = RoutingInfoBuilder{}.addStorageNode(flat::NodeId(1), hostname_);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 9000000;
    si.targetIds = {flat::TargetId(101), flat::TargetId(102), flat::TargetId(103)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  // No routed targets are eligible for GC capacity computation.
  EXPECT_TRUE(result.empty());
}

TEST_F(ComputeCapacityLimitsTest, QuerySpaceInfoFails) {
  // querySpaceInfo returns error -> node skipped, empty result.
  auto builder = RoutingInfoBuilder{}.addStorageNode(flat::NodeId(1), hostname_);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    return makeError(StatusCode::kUnknown, "disk error");
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  EXPECT_TRUE(result.empty());
}

TEST_F(ComputeCapacityLimitsTest, EmptyDiskSkipped) {
  // Disk with no targets -> skipped.
  auto builder = RoutingInfoBuilder{}.addStorageNode(flat::NodeId(1), hostname_);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 1000000;
    si.targetIds = {};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  EXPECT_TRUE(result.empty());
}

TEST_F(ComputeCapacityLimitsTest, MultipleNodesAggregated) {
  // Two local storage nodes, each with their own disk.
  // EC mapping with k=1 m=0 (no parity overhead).
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addStorageNode(flat::NodeId(2), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(201), flat::ChainId(2), flat::NodeId(2))
                     .addTarget(flat::TargetId(202), flat::ChainId(3), flat::NodeId(2))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(201), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(3), {{flat::TargetId(202), flat::PublicTargetState::SERVING}})
                     .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
                     .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(1),
                                    flat::ChainTableVersion(1),
                                    {flat::ChainId(1), flat::ChainId(2), flat::ChainId(3)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId nodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    if (nodeId == storage::NodeId(flat::NodeId(1))) {
      si.capacity = 2000000;
      si.targetIds = {flat::TargetId(101)};
    } else {
      si.capacity = 6000000;
      si.targetIds = {flat::TargetId(201), flat::TargetId(202)};
    }
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  ASSERT_EQ(result.size(), 3u);
  EXPECT_EQ(result[flat::ChainId(1)], 2000000u);
  EXPECT_EQ(result[flat::ChainId(2)], 3000000u);  // 6'000'000 / 2
  EXPECT_EQ(result[flat::ChainId(3)], 3000000u);
}

TEST_F(ComputeCapacityLimitsTest, RemoteNodeNotQueried) {
  // Only local nodes should be queried.
  auto builder =
      RoutingInfoBuilder{}.addStorageNode(flat::NodeId(1), hostname_).addStorageNode(flat::NodeId(2), "remote-host");
  auto &ri = builder.build();

  bool node2Queried = false;
  storageClient_.querySpaceInfoHandler_ = [&](storage::NodeId nodeId) -> Result<storage::SpaceInfoRsp> {
    if (nodeId == storage::NodeId(flat::NodeId(2))) {
      node2Queried = true;
    }
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 1000000;
    si.targetIds = {flat::TargetId(101)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  EXPECT_FALSE(node2Queried);
}

TEST_F(ComputeCapacityLimitsTest, MixedCrEcAcrossMultipleDisks) {
  // Node 1 has 2 disks, EC config k=6 m=2:
  //   Disk 1: 2 CR + 1 EC target, capacity 8'000'000
  //   Disk 2: 1 CR + 2 EC targets, capacity 8'000'000
  // Expected: Disk 1 CR capacity = 8'000'000 / 2 * 6/8 = 3'000'000
  //           Disk 2 CR capacity = 8'000'000 / 1 * 6/8 = 6'000'000
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     // CR chains
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
                     .addTarget(flat::TargetId(103), flat::ChainId(3), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(3), {{flat::TargetId(103), flat::PublicTargetState::SERVING}})
                     // EC chains
                     .addTarget(flat::TargetId(501), flat::ChainId(51), flat::NodeId(1))
                     .addTarget(flat::TargetId(502), flat::ChainId(52), flat::NodeId(1))
                     .addTarget(flat::TargetId(503), flat::ChainId(53), flat::NodeId(1))
                     .addChain(flat::ChainId(51), {{flat::TargetId(501), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(52), {{flat::TargetId(502), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(53), {{flat::TargetId(503), flat::PublicTargetState::SERVING}})
                     // Chain tables
                     .addChainTable(flat::ChainTableId(1),
                                    flat::ChainTableVersion(1),
                                    {flat::ChainId(1), flat::ChainId(2), flat::ChainId(3)})
                     .addChainTable(flat::ChainTableId(2),
                                    flat::ChainTableVersion(1),
                                    {flat::ChainId(51), flat::ChainId(52), flat::ChainId(53)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     6,
                                     2);

  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    // Disk 1: 2 CR (101, 102) + 1 EC (501)
    storage::SpaceInfo si1;
    si1.capacity = 8000000;
    si1.targetIds = {flat::TargetId(101), flat::TargetId(102), flat::TargetId(501)};
    rsp.spaceInfos.push_back(si1);
    // Disk 2: 1 CR (103) + 2 EC (502, 503)
    storage::SpaceInfo si2;
    si2.capacity = 8000000;
    si2.targetIds = {flat::TargetId(103), flat::TargetId(502), flat::TargetId(503)};
    rsp.spaceInfos.push_back(si2);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  ASSERT_EQ(result.size(), 3u);
  EXPECT_EQ(result[flat::ChainId(1)], 3000000u);  // 8'000'000 / 2 * 6/8 = 3'000'000
  EXPECT_EQ(result[flat::ChainId(2)], 3000000u);
  EXPECT_EQ(result[flat::ChainId(3)], 6000000u);  // 8'000'000 / 1 * 6/8 = 6'000'000
  // EC targets should NOT appear.
  EXPECT_EQ(result.count(flat::ChainId(51)), 0u);
  EXPECT_EQ(result.count(flat::ChainId(52)), 0u);
  EXPECT_EQ(result.count(flat::ChainId(53)), 0u);
}

TEST_F(ComputeCapacityLimitsTest, UnconfiguredCrTargetsShareCapacityWithEcMappedChains) {
  // Disk has 3 CR targets: 2 belong to a CR chain table with EC mapping (k=4 m=2),
  // 1 belongs to an unconfigured chain table without an EC mapping. All 3 share capacity.
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          // CR targets with EC mapping (chain table 1)
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
          .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
          // CR target without EC mapping (chain table 3, no mapping)
          .addTarget(flat::TargetId(103), flat::ChainId(3), flat::NodeId(1))
          .addChain(flat::ChainId(3), {{flat::TargetId(103), flat::PublicTargetState::SERVING}})
          .addChainTable(flat::ChainTableId(3), flat::ChainTableVersion(1), {flat::ChainId(3)})
          // EC chains
          .addTarget(flat::TargetId(201), flat::ChainId(11), flat::NodeId(1))
          .addChain(flat::ChainId(11), {{flat::TargetId(201), flat::PublicTargetState::SERVING}})
          // Chain tables for EC mapping
          .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(2)})
          .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(11)})
          // CrEcMapping: table 1 (CR) <-> table 2 (EC), k=4, m=2
          .addCrEcMapping(flat::CrEcMappingId(1),
                          flat::ChainTableId(1),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          4,
                          2);

  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 12000000;
    si.targetIds = {flat::TargetId(101), flat::TargetId(102), flat::TargetId(103), flat::TargetId(201)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  // All 3 CR targets share disk capacity; only mapped chains receive k * R / (k + m) scaling.
  ASSERT_EQ(result.size(), 3u);
  EXPECT_EQ(result[flat::ChainId(1)], 4000000u * 4 / 6);
  EXPECT_EQ(result[flat::ChainId(2)], 4000000u * 4 / 6);
  EXPECT_EQ(result[flat::ChainId(3)], 4000000u);
  EXPECT_EQ(result.count(flat::ChainId(11)), 0u);
}

TEST_F(ComputeCapacityLimitsTest, MultiReplicaCrChainsWithEcScaling) {
  // CR chains with 3 replicas each (R=3), EC config k=4 m=2.
  // Scaling factor = k * R / (k + m) = 4 * 3 / 6 = 2.
  // Each CR chain has 3 targets across 3 nodes; we test from one node's perspective.
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          .addStorageNode(flat::NodeId(2), "remote-host-1")
          .addStorageNode(flat::NodeId(3), "remote-host-2")
          // CR chain 1: 3 replicas (targets 101, 102, 103)
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(102), flat::ChainId(1), flat::NodeId(2))
          .addTarget(flat::TargetId(103), flat::ChainId(1), flat::NodeId(3))
          .addChain(flat::ChainId(1),
                    {{flat::TargetId(101), flat::PublicTargetState::SERVING},
                     {flat::TargetId(102), flat::PublicTargetState::SERVING},
                     {flat::TargetId(103), flat::PublicTargetState::SERVING}})
          // CR chain 2: 3 replicas (targets 201, 202, 203)
          .addTarget(flat::TargetId(201), flat::ChainId(2), flat::NodeId(1))
          .addTarget(flat::TargetId(202), flat::ChainId(2), flat::NodeId(2))
          .addTarget(flat::TargetId(203), flat::ChainId(2), flat::NodeId(3))
          .addChain(flat::ChainId(2),
                    {{flat::TargetId(201), flat::PublicTargetState::SERVING},
                     {flat::TargetId(202), flat::PublicTargetState::SERVING},
                     {flat::TargetId(203), flat::PublicTargetState::SERVING}})
          // EC chains
          .addTarget(flat::TargetId(301), flat::ChainId(11), flat::NodeId(1))
          .addChain(flat::ChainId(11), {{flat::TargetId(301), flat::PublicTargetState::SERVING}})
          // Chain tables
          .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(2)})
          .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(11)})
          // CrEcMapping: k=4, m=2
          .addCrEcMapping(flat::CrEcMappingId(1),
                          flat::ChainTableId(1),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          4,
                          2);

  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 6000000;
    // Local node 1 has 2 CR targets (101, 201) + 1 EC target (301)
    si.targetIds = {flat::TargetId(101), flat::TargetId(201), flat::TargetId(301)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  // 2 CR targets on disk -> perCrTargetCapacity = 6'000'000 / 2 = 3'000'000
  // k=4, m=2, R=3 (mode of target counts) -> scaling = 4*3/6 = 2
  // capacity = 3'000'000 * 2 = 6'000'000
  ASSERT_EQ(result.size(), 2u);
  EXPECT_EQ(result[flat::ChainId(1)], 6000000u);
  EXPECT_EQ(result[flat::ChainId(2)], 6000000u);
  // EC chain 11 should not appear in the result (it's an EC target, not CR).
  EXPECT_EQ(result.count(flat::ChainId(11)), 0u);
}

TEST_F(ComputeCapacityLimitsTest, ModeReplicaCountWithFaultyChain) {
  // 3 CR chains: 2 have 3 targets (normal), 1 has 4 targets (during recovery).
  // Mode should be 3, not 4.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addStorageNode(flat::NodeId(2), "remote-host-1")
                     .addStorageNode(flat::NodeId(3), "remote-host-2")
                     .addStorageNode(flat::NodeId(4), "remote-host-3")
                     // Chain 1: 3 targets (normal)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(1), flat::NodeId(2))
                     .addTarget(flat::TargetId(103), flat::ChainId(1), flat::NodeId(3))
                     .addChain(flat::ChainId(1),
                               {{flat::TargetId(101), flat::PublicTargetState::SERVING},
                                {flat::TargetId(102), flat::PublicTargetState::SERVING},
                                {flat::TargetId(103), flat::PublicTargetState::SERVING}})
                     // Chain 2: 3 targets (normal)
                     .addTarget(flat::TargetId(201), flat::ChainId(2), flat::NodeId(1))
                     .addTarget(flat::TargetId(202), flat::ChainId(2), flat::NodeId(2))
                     .addTarget(flat::TargetId(203), flat::ChainId(2), flat::NodeId(3))
                     .addChain(flat::ChainId(2),
                               {{flat::TargetId(201), flat::PublicTargetState::SERVING},
                                {flat::TargetId(202), flat::PublicTargetState::SERVING},
                                {flat::TargetId(203), flat::PublicTargetState::SERVING}})
                     // Chain 3: 4 targets (recovery - extra target added)
                     .addTarget(flat::TargetId(401), flat::ChainId(3), flat::NodeId(1))
                     .addTarget(flat::TargetId(402), flat::ChainId(3), flat::NodeId(2))
                     .addTarget(flat::TargetId(403), flat::ChainId(3), flat::NodeId(3))
                     .addTarget(flat::TargetId(404), flat::ChainId(3), flat::NodeId(4))
                     .addChain(flat::ChainId(3),
                               {{flat::TargetId(401), flat::PublicTargetState::SERVING},
                                {flat::TargetId(402), flat::PublicTargetState::SERVING},
                                {flat::TargetId(403), flat::PublicTargetState::SERVING},
                                {flat::TargetId(404), flat::PublicTargetState::SERVING}})
                     // EC chains
                     .addTarget(flat::TargetId(501), flat::ChainId(11), flat::NodeId(1))
                     .addChain(flat::ChainId(11), {{flat::TargetId(501), flat::PublicTargetState::SERVING}})
                     // Chain tables
                     .addChainTable(flat::ChainTableId(1),
                                    flat::ChainTableVersion(1),
                                    {flat::ChainId(1), flat::ChainId(2), flat::ChainId(3)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(11)})
                     // CrEcMapping: k=3, m=1
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     3,
                                     1);

  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 12000000;
    // Local node 1 has 3 CR targets (101, 201, 401) + 1 EC target (501)
    si.targetIds = {flat::TargetId(101), flat::TargetId(201), flat::TargetId(401), flat::TargetId(501)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto result = runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);

  // 3 CR targets on disk -> perCrTargetCapacity = 12'000'000 / 3 = 4'000'000
  // Mode of target counts: {3: 2, 4: 1} -> mode = 3
  // k=3, m=1, R=3 -> scaling = 3*3/4 = 9/4 = 2.25
  // capacity = 4'000'000 * 9 / 4 = 9'000'000
  ASSERT_EQ(result.size(), 3u);
  EXPECT_EQ(result[flat::ChainId(1)], 9000000u);
  EXPECT_EQ(result[flat::ChainId(2)], 9000000u);
  EXPECT_EQ(result[flat::ChainId(3)], 9000000u);
  EXPECT_EQ(result.count(flat::ChainId(51)), 0u);
}

// ===========================================================================
// buildChainToTableMap tests
// ===========================================================================

class BuildChainToTableMapTest : public ::testing::Test {
 protected:
  String hostname_{"test-host"};
};

TEST_F(BuildChainToTableMapTest, BasicMapping) {
  // Two chain tables, each with different chains.
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
          .addTarget(flat::TargetId(103), flat::ChainId(3), flat::NodeId(1))
          .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(3), {{flat::TargetId(103), flat::PublicTargetState::SERVING}})
          .addChainTable(flat::ChainTableId(10), flat::ChainTableVersion(1), {flat::ChainId(1)})
          .addChainTable(flat::ChainTableId(20), flat::ChainTableVersion(1), {flat::ChainId(2), flat::ChainId(3)});

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(10), flat::ChainTableId(20)}));
  auto result = locator.buildChainToTableMap(builder.build());

  ASSERT_EQ(result.size(), 3u);
  EXPECT_EQ(result[flat::ChainId(1)], flat::ChainTableId(10));
  EXPECT_EQ(result[flat::ChainId(2)], flat::ChainTableId(20));
  EXPECT_EQ(result[flat::ChainId(3)], flat::ChainTableId(20));
}

TEST_F(BuildChainToTableMapTest, EmptyConfiguredTablesStillMapsRoutingTables) {
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addDefaultChainTable();

  GcChainLocator locator(nullptr, hostname_);
  auto result = locator.buildChainToTableMap(builder.build());
  ASSERT_EQ(result.size(), 1u);
  EXPECT_EQ(result[flat::ChainId(1)], flat::ChainTableId(1));
}

TEST_F(BuildChainToTableMapTest, IncludesHistoricalVersionsAndPrefersConfiguredAssignments) {
  auto builder = RoutingInfoBuilder{}
                     .addChainTable(flat::ChainTableId(10), flat::ChainTableVersion(1), {flat::ChainId(1)})
                     .addChainTable(flat::ChainTableId(10), flat::ChainTableVersion(2), {flat::ChainId(2)})
                     .addChainTable(flat::ChainTableId(20), flat::ChainTableVersion(1), {flat::ChainId(2)})
                     .addChainTable(flat::ChainTableId(30), flat::ChainTableVersion(1), {flat::ChainId(3)});
  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(20)}));
  auto result = locator.buildChainToTableMap(builder.build());
  ASSERT_EQ(result.size(), 3u);
  EXPECT_EQ(result[flat::ChainId(1)], flat::ChainTableId(10));
  EXPECT_EQ(result[flat::ChainId(2)], flat::ChainTableId(20));
  EXPECT_EQ(result[flat::ChainId(3)], flat::ChainTableId(30));
}

TEST_F(ComputeCapacityLimitsTest, EmptyConfigurationIncludesChainsWithoutAnyChainTable) {
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(10), flat::ChainTableVersion(1), {flat::ChainId(1)});
  auto &ri = builder.build();
  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 1000000;
    si.targetIds = {flat::TargetId(101), flat::TargetId(102)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  auto equal = runComputeCapacityLimits(hostname_, {}, ri, storageClient_);
  ASSERT_EQ(equal.size(), 2u);
  EXPECT_EQ(equal[flat::ChainId(1)], 500000u);
  EXPECT_EQ(equal[flat::ChainId(2)], 500000u);

  auto ratios = runComputeCapacityLimits(hostname_, {}, ri, storageClient_, {{"10", 0.6}});
  ASSERT_EQ(ratios.size(), 2u);
  EXPECT_EQ(ratios[flat::ChainId(1)], 600000u);
  EXPECT_EQ(ratios[flat::ChainId(2)], 400000u);
}

// ===========================================================================
// computeCapacityLimits tests with chainTableCapacityRatio
// ===========================================================================

TEST_F(ComputeCapacityLimitsTest, PerChainTableCapacityRatio) {
  // Two chain tables on the same disk: table 1 gets 60%, table 3 gets 40%.
  // Table 1 has 2 CR targets, table 3 has 1 CR target.
  // EC mapping with k=1 m=0 (no parity overhead).
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          // CR targets for chain table 1
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
          .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
          // CR targets for chain table 3
          .addTarget(flat::TargetId(103), flat::ChainId(3), flat::NodeId(1))
          .addChain(flat::ChainId(3), {{flat::TargetId(103), flat::PublicTargetState::SERVING}})
          // EC chain
          .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
          .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
          // Chain tables
          .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(2)})
          .addChainTable(flat::ChainTableId(3), flat::ChainTableVersion(1), {flat::ChainId(3)})
          .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
          // CrEcMapping: table 1 -> EC table 2, k=1 m=0
          .addCrEcMapping(flat::CrEcMappingId(1),
                          flat::ChainTableId(1),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          1,
                          0)
          // CrEcMapping: table 3 -> EC table 2, k=1 m=0
          .addCrEcMapping(flat::CrEcMappingId(2),
                          flat::ChainTableId(3),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          1,
                          0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 10000000;
    si.targetIds = {flat::TargetId(101), flat::TargetId(102), flat::TargetId(103)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  std::map<std::string, double> ratios = {{"1", 0.6}, {"3", 0.4}};

  auto result = runComputeCapacityLimits(hostname_,
                                         makeChainTableMap({flat::ChainTableId(1), flat::ChainTableId(3)}),
                                         ri,
                                         storageClient_,
                                         ratios);

  ASSERT_EQ(result.size(), 3u);
  // Table 1: 10'000'000 * 0.6 = 6'000'000, divided by 2 targets = 3'000'000 each
  EXPECT_EQ(result[flat::ChainId(1)], 3000000u);
  EXPECT_EQ(result[flat::ChainId(2)], 3000000u);
  // Table 3: 10'000'000 * 0.4 = 4'000'000, divided by 1 target = 4'000'000
  EXPECT_EQ(result[flat::ChainId(3)], 4000000u);
}

TEST_F(ComputeCapacityLimitsTest, PerChainTableCapacityRatioWithUnlisted) {
  // Three chain tables on the same disk: table 1 gets 70%, tables 3 and 5 share 30%.
  // Table 1 has 1 CR target, table 3 has 1 CR target, table 5 has 1 CR target.
  // EC mapping with k=1 m=0 (no parity overhead).
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
                     .addTarget(flat::TargetId(103), flat::ChainId(3), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
                     .addChain(flat::ChainId(3), {{flat::TargetId(103), flat::PublicTargetState::SERVING}})
                     // EC chain
                     .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
                     .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
                     // Chain tables
                     .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1)})
                     .addChainTable(flat::ChainTableId(3), flat::ChainTableVersion(1), {flat::ChainId(2)})
                     .addChainTable(flat::ChainTableId(5), flat::ChainTableVersion(1), {flat::ChainId(3)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
                     // CrEcMappings: all tables -> EC table 2, k=1 m=0
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0)
                     .addCrEcMapping(flat::CrEcMappingId(2),
                                     flat::ChainTableId(3),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0)
                     .addCrEcMapping(flat::CrEcMappingId(3),
                                     flat::ChainTableId(5),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 10000000;
    si.targetIds = {flat::TargetId(101), flat::TargetId(102), flat::TargetId(103)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  // Only table 1 has a ratio. Tables 3 and 5 share remaining.
  std::map<std::string, double> ratios = {{"1", 0.7}};

  auto result =
      runComputeCapacityLimits(hostname_,
                               makeChainTableMap({flat::ChainTableId(1), flat::ChainTableId(3), flat::ChainTableId(5)}),
                               ri,
                               storageClient_,
                               ratios);

  ASSERT_EQ(result.size(), 3u);
  // Table 1: 10'000'000 * 0.7 = 7'000'000
  EXPECT_EQ(result[flat::ChainId(1)], 7000000u);
  // Tables 3 and 5 share 30%: 10'000'000 * 0.3 = 3'000'000, / 2 = 1'500'000
  EXPECT_EQ(result[flat::ChainId(2)], 1500000u);
  EXPECT_EQ(result[flat::ChainId(3)], 1500000u);
}

TEST_F(ComputeCapacityLimitsTest, EmptyRatioMapFallsBackToEqualDivision) {
  // Empty ratio map -> should behave exactly like the original equal division.
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(102), flat::ChainId(2), flat::NodeId(1))
          .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(2), {{flat::TargetId(102), flat::PublicTargetState::SERVING}})
          .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
          .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
          .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(2)})
          .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
          .addCrEcMapping(flat::CrEcMappingId(1),
                          flat::ChainTableId(1),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          1,
                          0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 4000000;
    si.targetIds = {flat::TargetId(101), flat::TargetId(102)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  std::map<std::string, double> emptyRatios;

  auto result =
      runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_, emptyRatios);

  ASSERT_EQ(result.size(), 2u);
  // 4'000'000 / 2 = 2'000'000 each (equal division)
  EXPECT_EQ(result[flat::ChainId(1)], 2000000u);
  EXPECT_EQ(result[flat::ChainId(2)], 2000000u);
}

TEST_F(ComputeCapacityLimitsTest, PerChainTableWithEcScaling) {
  // Per-chain-table ratio with EC scaling.
  // Table 1 gets 60%, table 3 gets 40%.
  // Table 1: 2 targets with 3 replicas each, EC k=4, m=2
  // Table 3: 1 target with 3 replicas, EC k=4, m=2
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          .addStorageNode(flat::NodeId(2), "remote-host-1")
          .addStorageNode(flat::NodeId(3), "remote-host-2")
          // CR chain 1: 3 replicas
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(102), flat::ChainId(1), flat::NodeId(2))
          .addTarget(flat::TargetId(103), flat::ChainId(1), flat::NodeId(3))
          .addChain(flat::ChainId(1),
                    {{flat::TargetId(101), flat::PublicTargetState::SERVING},
                     {flat::TargetId(102), flat::PublicTargetState::SERVING},
                     {flat::TargetId(103), flat::PublicTargetState::SERVING}})
          // CR chain 2: 3 replicas
          .addTarget(flat::TargetId(201), flat::ChainId(2), flat::NodeId(1))
          .addTarget(flat::TargetId(202), flat::ChainId(2), flat::NodeId(2))
          .addTarget(flat::TargetId(203), flat::ChainId(2), flat::NodeId(3))
          .addChain(flat::ChainId(2),
                    {{flat::TargetId(201), flat::PublicTargetState::SERVING},
                     {flat::TargetId(202), flat::PublicTargetState::SERVING},
                     {flat::TargetId(203), flat::PublicTargetState::SERVING}})
          // CR chain 3: 3 replicas (in table 3)
          .addTarget(flat::TargetId(301), flat::ChainId(3), flat::NodeId(1))
          .addTarget(flat::TargetId(302), flat::ChainId(3), flat::NodeId(2))
          .addTarget(flat::TargetId(303), flat::ChainId(3), flat::NodeId(3))
          .addChain(flat::ChainId(3),
                    {{flat::TargetId(301), flat::PublicTargetState::SERVING},
                     {flat::TargetId(302), flat::PublicTargetState::SERVING},
                     {flat::TargetId(303), flat::PublicTargetState::SERVING}})
          // EC chains
          .addTarget(flat::TargetId(501), flat::ChainId(51), flat::NodeId(1))
          .addChain(flat::ChainId(51), {{flat::TargetId(501), flat::PublicTargetState::SERVING}})
          // Chain tables
          .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(2)})
          .addChainTable(flat::ChainTableId(3), flat::ChainTableVersion(1), {flat::ChainId(3)})
          .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(51)})
          // CrEcMapping: k=4, m=2
          .addCrEcMapping(flat::CrEcMappingId(1),
                          flat::ChainTableId(1),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          4,
                          2)
          .addCrEcMapping(flat::CrEcMappingId(2),
                          flat::ChainTableId(3),
                          flat::ChainTableVersion(1),
                          flat::ChainTableId(2),
                          flat::ChainTableVersion(1),
                          4,
                          2);

  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 12000000;
    // Local node 1 has 3 CR targets (101, 201, 301) + 1 EC (501)
    si.targetIds = {flat::TargetId(101), flat::TargetId(201), flat::TargetId(301), flat::TargetId(501)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  std::map<std::string, double> ratios = {{"1", 0.6}, {"3", 0.4}};

  auto result = runComputeCapacityLimits(hostname_,
                                         makeChainTableMap({flat::ChainTableId(1), flat::ChainTableId(3)}),
                                         ri,
                                         storageClient_,
                                         ratios);

  ASSERT_EQ(result.size(), 3u);
  // Table 1: 12'000'000 * 0.6 = 7'200'000, / 2 targets = 3'600'000
  // EC scaling: k=4, m=2, R=3 -> 3'600'000 * 4 * 3 / 6 = 7'200'000
  EXPECT_EQ(result[flat::ChainId(1)], 7200000u);
  EXPECT_EQ(result[flat::ChainId(2)], 7200000u);
  // Table 3: 12'000'000 * 0.4 = 4'800'000, / 1 target = 4'800'000
  // EC scaling: k=4, m=2, R=3 -> 4'800'000 * 4 * 3 / 6 = 9'600'000
  EXPECT_EQ(result[flat::ChainId(3)], 9600000u);
}

TEST_F(ComputeCapacityLimitsTest, RatioForNonPresentTableReservesSpace) {
  // Ratio map references a chain table ID not on this disk.
  // Space should still be reserved for it — unlisted tables only get the remainder.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addTarget(flat::TargetId(901), flat::ChainId(91), flat::NodeId(1))
                     .addChain(flat::ChainId(91), {{flat::TargetId(901), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1)})
                     .addChainTable(flat::ChainTableId(2), flat::ChainTableVersion(1), {flat::ChainId(91)})
                     .addCrEcMapping(flat::CrEcMappingId(1),
                                     flat::ChainTableId(1),
                                     flat::ChainTableVersion(1),
                                     flat::ChainTableId(2),
                                     flat::ChainTableVersion(1),
                                     1,
                                     0);
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo si;
    si.capacity = 10000000;
    si.targetIds = {flat::TargetId(101)};
    rsp.spaceInfos.push_back(si);
    return rsp;
  };

  // Table 99 doesn't exist on this disk, but its 50% is still reserved.
  std::map<std::string, double> ratios = {{"99", 0.5}};

  auto result =
      runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_, ratios);

  ASSERT_EQ(result.size(), 1u);
  // Table 99 reserves 50%, so table 1 (unlisted) gets remaining 50%.
  // 10'000'000 * 0.5 / 1 = 5'000'000
  EXPECT_EQ(result[flat::ChainId(1)], 5000000u);
}

TEST_F(ComputeCapacityLimitsTest, DiskCapacityOverrideUniformAcrossHeterogeneousDisks) {
  // Two disks with different physical capacities (64 TiB vs 32 TiB), each hosting one CR target.
  // Setting diskCapacityOverride (32 TiB) makes both chains receive the same capacity limit while
  // GcDiskStatus preserves each disk's physical capacity and free space.
  auto builder =
      RoutingInfoBuilder{}
          .addStorageNode(flat::NodeId(1), hostname_)
          .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
          .addTarget(flat::TargetId(201), flat::ChainId(2), flat::NodeId(1))
          .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
          .addChain(flat::ChainId(2), {{flat::TargetId(201), flat::PublicTargetState::SERVING}})
          .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1), flat::ChainId(2)});
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo disk0;
    disk0.path = "/data/disk0";
    disk0.capacity = 64_TB;
    disk0.free = 50_TB;
    disk0.targetIds = {flat::TargetId(101)};
    rsp.spaceInfos.push_back(disk0);

    storage::SpaceInfo disk1;
    disk1.path = "/data/disk1";
    disk1.capacity = 32_TB;
    disk1.free = 20_TB;
    disk1.targetIds = {flat::TargetId(201)};
    rsp.spaceInfos.push_back(disk1);
    return rsp;
  };

  auto defaultResult =
      runComputeCapacityLimits(hostname_, makeChainTableMap({flat::ChainTableId(1)}), ri, storageClient_);
  ASSERT_EQ(defaultResult.size(), 2u);
  EXPECT_EQ(defaultResult[flat::ChainId(1)], 64_TB);
  EXPECT_EQ(defaultResult[flat::ChainId(2)], 32_TB);

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  robin_hood::unordered_set<flat::ChainId> emptyHeadSet;
  auto diskStatuses = folly::coro::blockingWait(
      locator.computeCapacityLimits(ri, storageClient_, emptyHeadSet, locator.buildChainToTableMap(ri), {}, 32_TB));
  ASSERT_EQ(diskStatuses.size(), 2u);

  EXPECT_EQ(diskStatuses[0].diskCapacity, 64_TB);
  EXPECT_EQ(diskStatuses[0].diskFree, 50_TB);
  ASSERT_EQ(diskStatuses[0].chains.size(), 1u);
  EXPECT_EQ(diskStatuses[0].chains[0].capacityLimit, 32_TB);

  EXPECT_EQ(diskStatuses[1].diskCapacity, 32_TB);
  EXPECT_EQ(diskStatuses[1].diskFree, 20_TB);
  ASSERT_EQ(diskStatuses[1].chains.size(), 1u);
  EXPECT_EQ(diskStatuses[1].chains[0].capacityLimit, 32_TB);
}

TEST_F(ComputeCapacityLimitsTest, DiskCapacityOverrideCannotExceedPhysicalCapacity) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addTarget(flat::TargetId(101), flat::ChainId(1), flat::NodeId(1))
                     .addChain(flat::ChainId(1), {{flat::TargetId(101), flat::PublicTargetState::SERVING}})
                     .addChainTable(flat::ChainTableId(1), flat::ChainTableVersion(1), {flat::ChainId(1)});
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [](storage::NodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    storage::SpaceInfo disk;
    disk.path = "/data/disk0";
    disk.capacity = 16_TB;
    disk.free = 8_TB;
    disk.targetIds = {flat::TargetId(101)};
    rsp.spaceInfos.push_back(disk);
    return rsp;
  };

  GcChainLocator locator(nullptr, hostname_, makeChainTableMap({flat::ChainTableId(1)}));
  robin_hood::unordered_set<flat::ChainId> emptyHeadSet;
  EXPECT_DEBUG_DEATH(
      {
        auto diskStatuses = folly::coro::blockingWait(locator.computeCapacityLimits(ri,
                                                                                    storageClient_,
                                                                                    emptyHeadSet,
                                                                                    locator.buildChainToTableMap(ri),
                                                                                    {{"1", 0.5}},
                                                                                    32_TB));
        ASSERT_EQ(diskStatuses.size(), 1u);
        EXPECT_EQ(diskStatuses[0].diskCapacity, 16_TB);
        EXPECT_EQ(diskStatuses[0].diskFree, 8_TB);
        ASSERT_EQ(diskStatuses[0].chains.size(), 1u);
        EXPECT_EQ(diskStatuses[0].chains[0].capacityLimit, 8_TB);
      },
      "");
}

TEST_F(ComputeCapacityLimitsTest, DiskCapacityOverrideWithTwoTablesAndEc) {
  // Each CR table has eight chains, with one head and one tail on each node. CR chains have
  // two replicas and a 4+2 EC mapping, with each group's targets on different nodes. Node 1 has
  // a 64 TiB disk, but limits are calculated using the 32 TiB override. Other disks are 32 TiB.
  // Table 1 is allocated 60% of that capacity; table 3 gets the remaining 40%.
  auto builder = RoutingInfoBuilder{}
                     .addStorageNode(flat::NodeId(1), hostname_)
                     .addStorageNode(flat::NodeId(2), "remote-host-1")
                     .addStorageNode(flat::NodeId(3), "remote-host-2")
                     .addStorageNode(flat::NodeId(4), "remote-host-3")
                     .addStorageNode(flat::NodeId(5), "remote-host-4")
                     .addStorageNode(flat::NodeId(6), "remote-host-5")
                     .addStorageNode(flat::NodeId(7), "remote-host-6")
                     .addStorageNode(flat::NodeId(8), "remote-host-7");

  // Both tables use the same head/tail pairs. Each group's EC targets occupy the six nodes
  // without its CR replicas.
  constexpr uint32_t crGroupNodes[8][2] = {
      {1, 2},
      {2, 3},
      {3, 4},
      {4, 5},
      {5, 6},
      {6, 7},
      {7, 8},
      {8, 1},
  };
  std::vector<storage::SpaceInfo> disks(8);
  std::vector<std::vector<std::pair<flat::ChainId, uint32_t>>> crChainsByNode(8);
  for (size_t i = 0; i < disks.size(); ++i) {
    disks[i].capacity = i == 0 ? 64_TB : 32_TB;
  }
  uint32_t nextChainId = 1;
  uint32_t nextTargetId = 1;
  uint32_t nextMappingId = 1;
  for (uint32_t table : {1u, 3u}) {
    std::vector<flat::ChainId> crChains;
    std::vector<flat::ChainId> ecChains;
    for (uint32_t group = 0; group < 8; ++group) {
      auto crChainId = flat::ChainId(nextChainId++);
      auto headTargetId = flat::TargetId(nextTargetId++);
      auto tailTargetId = flat::TargetId(nextTargetId++);
      auto headNode = crGroupNodes[group][0];
      auto tailNode = crGroupNodes[group][1];
      disks[headNode - 1].targetIds.push_back(headTargetId);
      disks[tailNode - 1].targetIds.push_back(tailTargetId);
      crChainsByNode[headNode - 1].emplace_back(crChainId, table);
      crChainsByNode[tailNode - 1].emplace_back(crChainId, table);
      builder.addTarget(headTargetId, crChainId, flat::NodeId(headNode))
          .addTarget(tailTargetId, crChainId, flat::NodeId(tailNode))
          .addChain(
              crChainId,
              {{headTargetId, flat::PublicTargetState::SERVING}, {tailTargetId, flat::PublicTargetState::SERVING}});
      crChains.push_back(crChainId);

      for (uint32_t node = 1; node <= 8; ++node) {
        if (node == headNode || node == tailNode) {
          continue;
        }
        auto ecChainId = flat::ChainId(nextChainId++);
        auto ecTargetId = flat::TargetId(nextTargetId++);
        disks[node - 1].targetIds.push_back(ecTargetId);
        builder.addTarget(ecTargetId, ecChainId, flat::NodeId(node))
            .addChain(ecChainId, {{ecTargetId, flat::PublicTargetState::SERVING}});
        ecChains.push_back(ecChainId);
      }
    }
    builder.addChainTable(flat::ChainTableId(table), flat::ChainTableVersion(1), std::move(crChains))
        .addChainTable(flat::ChainTableId(table + 1), flat::ChainTableVersion(1), std::move(ecChains))
        .addCrEcMapping(flat::CrEcMappingId(nextMappingId++),
                        flat::ChainTableId(table),
                        flat::ChainTableVersion(1),
                        flat::ChainTableId(table + 1),
                        flat::ChainTableVersion(1),
                        4,
                        2);
  }
  auto &ri = builder.build();

  storageClient_.querySpaceInfoHandler_ = [&disks](storage::NodeId nodeId) -> Result<storage::SpaceInfoRsp> {
    storage::SpaceInfoRsp rsp;
    rsp.spaceInfos.push_back(disks[nodeId.toUnderType() - 1]);
    return rsp;
  };

  std::map<std::string, double> ratios = {{"1", 0.6}};
  // EC targets do not count in the divisor. With k=4, m=2 and R=2, scaling is 4 * 2 / (4+2) = 4/3.
  // The table capacity and each integer division are rounded down to whole bytes.
  // Each table has two CR targets per disk, so the per-chain limits on each disk are:
  // Table 1: 32 TiB * 0.6 / 2 * 4/3.
  // Unlisted table 3: 32 TiB * 0.4 / 2 * 4/3.
  for (uint32_t node = 1; node <= 8; ++node) {
    auto hostname = node == 1 ? hostname_ : fmt::format("remote-host-{}", node - 1);
    auto result = runComputeCapacityLimits(hostname,
                                           makeChainTableMap({flat::ChainTableId(1), flat::ChainTableId(3)}),
                                           ri,
                                           storageClient_,
                                           ratios,
                                           32_TB);
    ASSERT_EQ(result.size(), 4u);
    for (const auto &[chainId, table] : crChainsByNode[node - 1]) {
      auto tableCapacity = static_cast<uint64_t>(32_TB * (table == 1 ? 0.6 : 0.4));
      auto expectedLimit = tableCapacity / 2 * 4 * 2 / (4 + 2);
      auto it = result.find(chainId);
      ASSERT_NE(it, result.end());
      EXPECT_EQ(it->second, expectedLimit);
    }
  }
}

TEST(GcWorkerConfigTest, DiskCapacityOverrideHotUpdateAndValidation) {
  GcWorkerConfig cfg;
  EXPECT_EQ(cfg.disk_capacity_override(), 0_B);

  ASSERT_OK(cfg.atomicallyUpdate(std::string_view{"disk_capacity_override = '7TB'"}, /*isHotUpdate=*/true));
  EXPECT_EQ(cfg.disk_capacity_override(), 7_TB);

  ASSERT_OK(cfg.atomicallyUpdate(std::string_view{"disk_capacity_override = '7680G'"}, /*isHotUpdate=*/true));
  EXPECT_EQ(cfg.disk_capacity_override(), 7680_G);

  ASSERT_OK(cfg.atomicallyUpdate(std::string_view{"disk_capacity_override = '256TB'"}, /*isHotUpdate=*/true));
  EXPECT_EQ(cfg.disk_capacity_override(), 256_TB);

  // Invalid values are rejected and preserve the previous setting.
  EXPECT_FALSE(cfg.atomicallyUpdate(std::string_view{"disk_capacity_override = 'invalid'"}, /*isHotUpdate=*/true));
  EXPECT_EQ(cfg.disk_capacity_override(), 256_TB);

  // Resetting to 0 disables the override.
  ASSERT_OK(cfg.atomicallyUpdate(std::string_view{"disk_capacity_override = '0'"}, /*isHotUpdate=*/true));
  EXPECT_EQ(cfg.disk_capacity_override(), 0_B);
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
