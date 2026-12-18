#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest.h>

#include "client/kvcache/KvCacheClient.h"
#include "common/utils/Coroutine.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {
namespace {

using namespace hf3fs::kvcache;

static const std::string kTestTable = "test";

class GcWorkerIntegrationTest : public ::testing::Test {
 protected:
  static constexpr flat::ChainTableId kCrChainTableId{1};
  static constexpr flat::ChainTableId kEcChainTableId{2};

  void SetUp() override {
    clusterConfig_.set_num_storage_servers(1);
    clusterConfig_.set_num_disks_per_server(2);
    clusterConfig_.set_disable_meta(true);
    clusterConfig_.set_enable_gc(true);

    cluster_ = std::make_unique<Cluster>(clusterConfig_);
    ASSERT_OK(cluster_->start());
    ASSERT_TRUE(cluster_->waitStorageNodeStatus(cluster_->nodeIds()));

    // Create a CR chain table on disk 0 and an EC chain table on disk 1.
    ASSERT_OK(cluster_->createTargetsAndChainTable(kCrChainTableId, 1 /*targetsPerDisk*/, 1 /*targetsPerChain*/));
    ASSERT_OK(cluster_->createTargetsAndChainTable(kEcChainTableId, 1 /*targetsPerDisk*/, 1 /*targetsPerChain*/));
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds()));
    ASSERT_TRUE(cluster_->waitStorageChainStatus(cluster_->chainIds(kCrChainTableId)));
    ASSERT_TRUE(cluster_->waitStorageChainStatus(cluster_->chainIds(kEcChainTableId)));

    // Create a CrEcMapping so computeCapacityLimits() recognizes the CR targets.
    ASSERT_OK(cluster_->createCrEcMapping(kCrChainTableId, kEcChainTableId, /*crGroupSize=*/1, /*k=*/1, /*m=*/0));

    crChains_ = cluster_->chainIds(kCrChainTableId);
    ASSERT_FALSE(crChains_.empty());

    // Create a KvCacheClient for writing and listing blobs.
    fsClient_ = cluster_->createFsClient();
    ASSERT_NE(fsClient_, nullptr);

    KvTableConfig tableConfig;
    tableConfig.set_name(kTestTable);
    tableConfig.set_chains_per_tree(4);
    tableConfig.set_cr_chain_table_id(kCrChainTableId);
    tableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
    ASSERT_TRUE(kvConfig_.set_table_configs({tableConfig}));

    storageConfig_.retry().set_init_wait_time(1_s);
    storageConfig_.retry().set_max_wait_time(3_s);
    storageConfig_.retry().set_max_retry_time(30_s);

    kvClient_ = std::make_unique<KvCacheClient>(kvConfig_, storageConfig_, *fsClient_->mgmtd_client());
    ASSERT_OK(kvClient_->start(folly::getGlobalCPUExecutor()));
  }

  void TearDown() override {
    if (kvClient_) {
      kvClient_->stop();
      kvClient_.reset();
    }
    if (fsClient_) {
      fsClient_->stop();
      fsClient_.reset();
    }
    if (cluster_) {
      cluster_->stop();
      cluster_.reset();
    }
  }

  /// List all blobs on a chain via KvCacheClient::listBlobs.
  std::vector<KvBlobInfo> listAllBlobs(flat::ChainId chainId) {
    std::vector<KvBlobInfo> result;
    std::optional<ListCursor> cursor;
    while (true) {
      auto listResult = folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, chainId, cursor, 1000));
      if (listResult.hasError()) {
        XLOGF(ERR, "listBlobs failed: {}", listResult.error());
        break;
      }
      for (auto &blob : listResult.value().blobs) {
        result.push_back(std::move(blob));
      }
      if (!listResult.value().nextCursor) {
        break;
      }
      cursor = std::move(listResult.value().nextCursor);
    }
    return result;
  }

  ClusterConfig clusterConfig_;
  std::unique_ptr<Cluster> cluster_;
  std::shared_ptr<client::fs::Client> fsClient_;
  KvCacheClientConfig kvConfig_;
  storage::client::StorageClient::Config storageConfig_;
  std::unique_ptr<KvCacheClient> kvClient_;
  std::vector<flat::ChainId> crChains_;
};

TEST_F(GcWorkerIntegrationTest, GcDeletesAllBlobsWhenWatermarkIsZero) {
  // The GC worker config has watermark near 0, meaning any data triggers GC.
  // We write several blobs then wait for GC to clean them up.

  auto chainId = crChains_.front();
  const size_t blobSize = 1024;  // Small CR blob (below EC threshold)
  const int numBlobs = 4;

  // Write blobs via KvCacheClient.
  for (int i = 0; i < numBlobs; i++) {
    std::vector<uint8_t> data(blobSize, 0xAB);
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(data.data(), data.size());
    KvBlobUpdate update(KvBlobKey(fmt::format("blob-{}", i), fmt::format("blob-{}", i), 0),
                        std::move(rdmaBuf),
                        blobSize);
    XLOGF(INFO, "TEST: writing blob {} to chain {}", i, chainId);
    auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    ASSERT_EQ(writeResults.size(), 1u);
    ASSERT_TRUE(writeResults[0]) << writeResults[0].error().describe();
  }

  // Verify blobs exist.
  auto blobsBefore = listAllBlobs(chainId);
  XLOGF(INFO, "TEST: blobs before GC: {}", blobsBefore.size());
  ASSERT_EQ(static_cast<int>(blobsBefore.size()), numBlobs);

  // Wait for the GC worker to run and delete the blobs.
  // The GC scan interval is 2s, so we wait up to 30s for all blobs to be cleaned.
  bool allDeleted = false;
  for (int attempt = 0; attempt < 60; attempt++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    auto blobsAfter = listAllBlobs(chainId);
    XLOGF(INFO, "TEST: attempt {}: blobs remaining: {}", attempt, blobsAfter.size());
    if (blobsAfter.empty()) {
      allDeleted = true;
      break;
    }
  }

  ASSERT_TRUE(allDeleted) << "GC worker did not delete all blobs within timeout";
}

}  // namespace
}  // namespace hf3fs::testing
