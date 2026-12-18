#include <thread>

#include "common/serde/Serde.h"
#include "storage/service/StorageServer.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::test {
namespace {

using namespace hf3fs::test;

struct LegacySyncStartReq {
  SERDE_STRUCT_FIELD(vChainId, VersionedChainId{});
};

struct LegacyTargetSyncInfo {
  SERDE_STRUCT_FIELD(metas, ChunkMetaVector{});
};

class TestSyncStart : public UnitTestFabric, public ::testing::Test {
 protected:
  TestSyncStart()
      : UnitTestFabric(SystemSetupConfig{128_KB /*chunkSize*/,
                                         1 /*numChains*/,
                                         1 /*numReplicas*/,
                                         1 /*numStorageNodes*/,
                                         {folly::fs::temp_directory_path()} /*dataPaths*/,
                                         hf3fs::Path() /*clientConfig*/,
                                         hf3fs::Path() /*serverConfig*/,
                                         {} /*storageEndpoints*/,
                                         0 /*serviceLevel*/,
                                         0 /*listenPort*/,
                                         client::StorageClient::ImplementationType::RPC,
                                         false,
                                         true}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }
};

TEST_F(TestSyncStart, DISABLED_Normal) {
  net::Client::Config config;
  client::StorageMessenger messenger(config);
  ASSERT_TRUE(messenger.start());

  auto addr = storageServers_.back()->groups().front()->addressList().front();

  std::optional<hf3fs::flat::ChainInfo> firstChain;
  updateRoutingInfo([&](auto &routingInfo) {
    auto *chainTable = routingInfo.getChainTable(kTableId());
    firstChain = routingInfo.chains[chainTable->chains.front()];

    for (auto &[id, chain] : routingInfo.chains) {
      chain.targets.back().publicState = flat::PublicTargetState::SYNCING;
      chain.chainVersion = flat::ChainVersion{2};
      routingInfo.targets[chain.targets.back().targetId].localState = flat::LocalTargetState::ONLINE;
      routingInfo.targets[chain.targets.back().targetId].publicState = flat::PublicTargetState::SYNCING;
    }
  });
  std::this_thread::sleep_for(1000_ms);

  SyncStartReq syncStartReq;
  syncStartReq.vChainId.chainId = firstChain->chainId;
  syncStartReq.vChainId.chainVer = firstChain->chainVersion;
  auto syncStartResult = folly::coro::blockingWait(messenger.syncStart(addr, syncStartReq));
  ASSERT_OK(syncStartResult);

  SyncDoneReq syncDoneReq;
  syncDoneReq.vChainId.chainId = firstChain->chainId;
  syncDoneReq.vChainId.chainVer = firstChain->chainVersion;
  auto syncDoneResult = folly::coro::blockingWait(messenger.syncDone(addr, syncDoneReq));
  ASSERT_OK(syncDoneResult);
}

TEST(TestSyncStartSerde, BackwardCompatibleTrailingFields) {
  LegacySyncStartReq oldReq;
  oldReq.vChainId = VersionedChainId{ChainId{1}, ChainVer{2}};
  SyncStartReq newReq;
  ASSERT_OK(serde::deserialize(newReq, serde::serialize(oldReq)));
  ASSERT_EQ(newReq.vChainId, oldReq.vChainId);
  ASSERT_FALSE(newReq.rdmaPull.valid());
  ASSERT_FALSE(newReq.acceptCompressedRdmaPull);

  newReq.rdmaPull = net::RDMAPullRequest{Uuid::random(), 4096, 1_MB};
  newReq.acceptCompressedRdmaPull = true;
  LegacySyncStartReq decodedOldReq;
  ASSERT_OK(serde::deserialize(decodedOldReq, serde::serialize(newReq)));
  ASSERT_EQ(decodedOldReq.vChainId, newReq.vChainId);

  LegacyTargetSyncInfo oldRsp;
  oldRsp.metas.emplace_back();
  TargetSyncInfo newRsp;
  ASSERT_OK(serde::deserialize(newRsp, serde::serialize(oldRsp)));
  ASSERT_EQ(newRsp.metas.size(), 1);
  ASSERT_FALSE(newRsp.rdmaPull.valid());
  ASSERT_EQ(newRsp.rdmaPullCompression, SyncStartCompression::NONE);
  ASSERT_EQ(newRsp.rdmaPullUncompressedBytes, 0);
}

TEST(TestSyncStartConfig, RDMAPullDisabledByDefault) {
  ResyncWorker::Config config;
  ASSERT_FALSE(config.enable_rdma_pull());
  ASSERT_FALSE(config.enable_paged_sync());
  ASSERT_EQ(config.metadata_page_size(), 1u << 20);
  ASSERT_FALSE(config.set_metadata_page_size(0));
  ASSERT_TRUE(config.set_metadata_page_size(32));
  ASSERT_EQ(config.metadata_page_size(), 32);
  ASSERT_EQ(config.metadata_concurrency_limiter().max_concurrency(), 16);
  ASSERT_EQ(config.batch_concurrency_limiter().max_concurrency(), 64);
  ASSERT_FALSE(config.set_batch_size(0));
  ASSERT_TRUE(config.set_batch_size(32));
  ASSERT_EQ(config.batch_size(), 32);
}

}  // namespace
}  // namespace hf3fs::storage::test
