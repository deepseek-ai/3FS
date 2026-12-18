#include <gtest/gtest.h>

#include "client/storage/RpcRdmaSafety.h"
#include "common/net/Server.h"
#include "common/serde/Serde.h"
#include "common/serde/Service.h"
#include "fbs/storage/Common.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

// Preserve the old wire layouts independently of the current request definitions.
struct LegacyCreateTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(diskIndex, uint32_t{});
  SERDE_STRUCT_FIELD(physicalFileCount, 256u);
  SERDE_STRUCT_FIELD(chunkSizeList, (std::vector<Size>{512_KB, 1_MB, 2_MB, 4_MB, 16_MB, 64_MB}));
  SERDE_STRUCT_FIELD(allowExistingTarget, true);
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(addChunkSize, false);
  SERDE_STRUCT_FIELD(useNewChunkEngine, false);
  SERDE_STRUCT_FIELD(maxDiskSpaceUsageRatio, 1.0);
};

struct LegacyOfflineTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(force, false);
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
};

struct LegacyRemoveTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(force, false);
};

struct LegacyEnableTargetReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(moveToChainId, std::optional<ChainId>{});
};

template <typename Request, typename LegacyRequest>
void checkAdminRequestCompatibility(const LegacyRequest &legacy) {
  static_assert(detail::definitelyNoRdmaRemoteBuffer<Request>());
  const auto legacyBytes = serde::serialize(legacy);
  Request current;
  ASSERT_OK(serde::deserialize(current, legacyBytes));
  EXPECT_EQ(current.targetId, legacy.targetId);
  EXPECT_EQ(current.userInfo, flat::UserInfo{});

  current.userInfo = flat::UserInfo{flat::Uid{42}, flat::Gid{43}, {flat::Gid{44}}, "storage-admin-test-token"};
  const auto currentBytes = serde::serialize(current);
  Request roundTrip;
  ASSERT_OK(serde::deserialize(roundTrip, currentBytes));
  EXPECT_EQ(roundTrip.userInfo, current.userInfo);

  LegacyRequest oldReader;
  ASSERT_OK(serde::deserialize(oldReader, currentBytes));
  EXPECT_EQ(serde::serialize(oldReader), legacyBytes);

  // HTTP/remote-call accepts the same credentials, while ordinary request logging redacts them.
  Request jsonRequest;
  ASSERT_OK(serde::fromJsonString(
      jsonRequest,
      R"({"targetId":42,"userInfo":{"uid":42,"gid":43,"groups":[44],"token":"storage-admin-test-token"}})"));
  EXPECT_EQ(jsonRequest.userInfo, current.userInfo);
  EXPECT_EQ(fmt::format("{}", current).find(current.userInfo.token), std::string::npos);
  EXPECT_EQ(serde::toJsonString(current).find(current.userInfo.token), std::string::npos);
}

TEST(StorageAdminRequests, CreateTargetCompatibility) {
  LegacyCreateTargetReq oldServer;
  ASSERT_OK(serde::deserialize(oldServer, serde::serialize(CreateTargetReq{})));
  EXPECT_TRUE(oldServer.useNewChunkEngine);

  LegacyCreateTargetReq legacy;
  legacy.targetId = TargetId{42};
  legacy.diskIndex = 7;
  legacy.physicalFileCount = 16;
  legacy.chunkSizeList = {1_MB, 4_MB};
  legacy.allowExistingTarget = false;
  legacy.chainId = ChainId{43};
  legacy.addChunkSize = true;
  legacy.useNewChunkEngine = true;
  legacy.maxDiskSpaceUsageRatio = 0.9;
  checkAdminRequestCompatibility<CreateTargetReq>(legacy);
}

TEST(StorageAdminRequests, OfflineTargetCompatibility) {
  LegacyOfflineTargetReq legacy;
  legacy.targetId = TargetId{42};
  legacy.force = true;
  legacy.vChainId = VersionedChainId{ChainId{43}};
  checkAdminRequestCompatibility<OfflineTargetReq>(legacy);
}

TEST(StorageAdminRequests, RemoveTargetCompatibility) {
  LegacyRemoveTargetReq legacy;
  legacy.targetId = TargetId{42};
  legacy.force = true;
  checkAdminRequestCompatibility<RemoveTargetReq>(legacy);
}

TEST(StorageAdminRequests, EnableTargetCompatibility) {
  LegacyEnableTargetReq legacy;
  legacy.targetId = TargetId{42};
  legacy.moveToChainId = ChainId{43};
  checkAdminRequestCompatibility<EnableTargetReq>(legacy);
}

struct LegacyGetAllChunkMetadataReq {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
  SERDE_STRUCT_FIELD(ignoreTargetState, false);
};

struct LegacyGetAllChunkMetadataRsp {
  SERDE_STRUCT_FIELD(chunkMetaVec, ChunkMetaVector{});
};

SERDE_SERVICE(LegacyMetadataSerde, 3) {
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(getAllChunkMetadata, 13, LegacyGetAllChunkMetadataReq, LegacyGetAllChunkMetadataRsp);
};

class LegacyMetadataService : public serde::ServiceWrapper<LegacyMetadataService, LegacyMetadataSerde> {
 public:
  std::atomic<unsigned> calls{};
  std::atomic<TargetId> lastTarget{};
  std::atomic<ChainId> lastChain{};
  std::atomic<ChainVer> lastChainVer{};
  std::atomic<bool> oversized{};

  CoTryTask<LegacyGetAllChunkMetadataRsp> getAllChunkMetadata(serde::CallContext &,
                                                              const LegacyGetAllChunkMetadataReq &req) {
    ++calls;
    lastTarget = req.targetId;
    lastChain = req.vChainId.chainId;
    lastChainVer = req.vChainId.chainVer;
    EXPECT_FALSE(req.ignoreTargetState);
    if (oversized) co_return makeError(StatusCode::kInvalidArg, "serialized response exceeds 2 GiB");
    // Always return the legacy full response to also exercise the client's protection on continuation.
    LegacyGetAllChunkMetadataRsp response;
    response.chunkMetaVec.emplace_back().chunkId = ChunkId(1, 1);
    response.chunkMetaVec.emplace_back().chunkId = ChunkId(1, 2);
    co_return response;
  }
};

using TestLegacyMetadataServer = net::test::SetupIB;

TEST_F(TestLegacyMetadataServer, RpcClientAcceptsFullResponseOnlyAtStart) {
  net::Server::Config serverConfig;
  serverConfig.groups(0).set_network_type(net::Address::RDMA);
  net::Server server(serverConfig);
  ASSERT_OK(server.setup());
  auto service = std::make_shared<LegacyMetadataService>();
  ASSERT_OK(server.addSerdeService(service));
  ASSERT_OK(server.start());

  const ChainId chain{17};
  const TargetId target{23};
  const NodeId node{5};
  const SlimChainInfo route{.chainId = chain,
                            .version = ChainVer{7},
                            .totalNumTargets = 1,
                            .servingTargets = {{target, node}}};
  test::FakeMgmtdClient mgmtd(
      test::UnitTestFabric::createRoutingInfo({{chain, route}},
                                              {{node, server.groups().front()->addressList().front()}}));
  StorageClient::Config clientConfig;
  clientConfig.set_implementation_type(StorageClient::ImplementationType::RPC);
  auto client = StorageClient::create(ClientId::random(), clientConfig, *mgmtd.asCommon(), {});
  ASSERT_NE(client, nullptr);

  std::optional<ChunkId> nextBegin = ChunkId(1, 1);
  auto first = folly::coro::blockingWait(client->getAllChunkMetadata(chain, target, {}, 1, &nextBegin));
  ASSERT_OK(first);
  EXPECT_FALSE(nextBegin);
  ASSERT_EQ(first->size(), 2u);
  EXPECT_EQ(first->front().chunkId, ChunkId(1, 1));
  EXPECT_EQ(first->back().chunkId, ChunkId(1, 2));
  EXPECT_EQ(service->lastTarget.load(), target);
  EXPECT_EQ(service->lastChain.load(), ChainId{});
  EXPECT_EQ(service->lastChainVer.load(), ChainVer{});
  EXPECT_EQ(service->calls.load(), 1u);

  nextBegin = ChunkId(1, 2);
  auto continuation = folly::coro::blockingWait(client->getAllChunkMetadata(chain, target, *nextBegin, 1, &nextBegin));
  ASSERT_ERROR(continuation, StatusCode::kNotImplemented);
  ASSERT_EQ(nextBegin, ChunkId(1, 2));
  EXPECT_EQ(service->lastTarget.load(), target);
  EXPECT_EQ(service->lastChain.load(), chain);
  EXPECT_EQ(service->lastChainVer.load(), route.version);
  EXPECT_EQ(service->calls.load(), 2u);

  auto full = folly::coro::blockingWait(client->getAllChunkMetadata(chain, target, *nextBegin, 0, &nextBegin));
  ASSERT_OK(full);
  EXPECT_FALSE(nextBegin);
  EXPECT_EQ(full->size(), 2u);
  EXPECT_EQ(service->lastTarget.load(), target);
  EXPECT_EQ(service->lastChain.load(), ChainId{});
  EXPECT_EQ(service->lastChainVer.load(), ChainVer{});
  EXPECT_EQ(service->calls.load(), 3u);

  service->oversized = true;
  auto rejected = folly::coro::blockingWait(client->getAllChunkMetadata(chain, target, {}, 1, &nextBegin));
  ASSERT_ERROR(rejected, StatusCode::kInvalidArg);
  EXPECT_EQ(service->calls.load(), 4u);
}

}  // namespace
}  // namespace hf3fs::storage::client
