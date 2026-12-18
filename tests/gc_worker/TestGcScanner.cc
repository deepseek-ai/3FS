#include <algorithm>
#include <atomic>
#include <cstdint>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "client/kvcache/KvCacheClient.h"
#include "client/mgmtd/MgmtdClient.h"
#include "gc_worker/service/GcScanner.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::gc_worker::server {
namespace {

using namespace hf3fs::kvcache;

class ScannerRoutingStubFactory : public client::MgmtdClient::MgmtdStubFactory {
 public:
  ScannerRoutingStubFactory(std::shared_ptr<flat::RoutingInfo> routing, net::Address address)
      : routing_(std::move(routing)) {
    primary_.nodeId = flat::NodeId(999999);
    primary_.type = flat::NodeType::MGMTD;
    flat::ServiceGroupInfo group;
    group.services.insert("Mgmtd");
    group.endpoints.push_back(address);
    primary_.serviceGroups.push_back(std::move(group));
  }

  std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList) override {
    auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
    stub->set_getPrimaryMgmtdFunc([primary = primary_](const mgmtd::GetPrimaryMgmtdReq &) {
          return mgmtd::GetPrimaryMgmtdRsp::create(primary);
        })
        .set_getRoutingInfoFunc([routing = routing_](const mgmtd::GetRoutingInfoReq &) {
          return mgmtd::GetRoutingInfoRsp::create(routing);
        });
    return stub;
  }

 private:
  std::shared_ptr<flat::RoutingInfo> routing_;
  flat::PersistentNodeInfo primary_;
};

class GcScannerTest : public test::UnitTestFabric, public ::testing::Test {
 protected:
  GcScannerTest()
      : UnitTestFabric(test::SystemSetupConfig{128_KB,
                                               1 /*numChains*/,
                                               2 /*numReplicas*/,
                                               2 /*numStorageNodes*/,
                                               {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    clientConfig_.retry().set_max_retry_time(1_s);

    KvTableConfig table;
    table.set_name(tables_.front());
    table.set_chains_per_tree(1);
    table.set_cr_chain_table_id(kTableId());
    table.set_cr_chain_table_version(flat::ChainTableVersion(1));
    ASSERT_TRUE(config_.kvcache_client().set_table_configs({table}));
    kvClient_ = std::make_shared<KvCacheClient>(config_.kvcache_client(), clientConfig_, *mgmtdForClient_);
    ASSERT_OK(kvClient_->start(folly::getKeepAliveToken(&requestExe_)));

    config_.set_gc_list_batch_size(1);
    config_.set_gc_scan_batch_size(1);
    config_.set_gc_delete_batch_size(1);
    config_.gc_delete_batch_window().set_enable(false);
    config_.set_hotspot_evict_threshold(0_B);

    auto routing = std::make_shared<flat::RoutingInfo>(*getRoutingInfo());
    for (auto &[_, node] : routing->nodes) {
      node.app.hostname = "gc-scanner-test";
      node.status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    }
    auto address = net::Address::from("127.0.0.1:19099").value();
    mgmtdConfig_.set_mgmtd_server_addresses({address});
    mgmtd_ = std::make_shared<client::MgmtdClient>("",
                                                   std::make_unique<ScannerRoutingStubFactory>(routing, address),
                                                   mgmtdConfig_);
    folly::coro::blockingWait(mgmtd_->start(&requestExe_, false));
    ASSERT_OK(folly::coro::blockingWait(mgmtd_->refreshRoutingInfo(true)));
    status_ = std::make_shared<folly::Synchronized<GcChainSummary>>();
  }

  void TearDown() override {
    if (mgmtd_) {
      folly::coro::blockingWait(mgmtd_->stop());
      mgmtd_.reset();
    }
    if (kvClient_) {
      kvClient_->stop();
      kvClient_.reset();
    }
    tearDownStorageSystem();
  }

  void writeBlob(const KvBlobKey &key, uint64_t size) {
    std::vector<uint8_t> data(size, 0x5a);
    auto buffer = net::RDMABuf::createFromUserBuffer(data.data(), data.size());
    KvBlobUpdate update(key, buffer, size);
    auto results = folly::coro::blockingWait(kvClient_->write(tables_.front(), {&update, 1}));
    ASSERT_EQ(results.size(), 1u);
    ASSERT_OK(results[0]);
  }

  GcWorkerConfig config_;
  std::vector<String> tables_{"test"};
  std::shared_ptr<KvCacheClient> kvClient_;
  client::MgmtdClient::Config mgmtdConfig_;
  std::shared_ptr<client::MgmtdClient> mgmtd_;
  ChainStatusPtr status_;
};

TEST_F(GcScannerTest, ScannerAppliesDiskCapacityOverride) {
  // The scanner uses the hot-updated disk capacity override to decide whether to evict blobs,
  // while still reporting the disk's actual capacity.
  const KvBlobKey root("blob-a", "blob-a", 0);
  for (uint32_t depth = 1; depth <= 4; ++depth) {
    ASSERT_NO_FATAL_FAILURE(writeBlob(KvBlobKey(fmt::format("blob-{}", depth), root.root, depth), 256));
  }

  config_.set_enable_evict(true);
  config_.set_gc_watermark_ratio(0.5);
  ASSERT_TRUE(config_.set_disk_capacity_override(2_KB));

  DynamicCoroutinesPool pool(config_.gc_pool(), "TestGcPool");
  ASSERT_OK(pool.start());
  SCOPE_EXIT { pool.stopAndJoin(); };

  auto stopping = std::make_shared<std::atomic<bool>>(false);
  std::vector<GcDiskStatus> publishedDisks;
  robin_hood::unordered_set<flat::ChainId> inProgress;
  auto runScanner = [&]() {
    auto now = UtcClock::now();
    GcScanner scanner(config_,
                      GcScanner::Dependencies{
                          .mgmtdClient = mgmtd_,
                          .storageClient = storageClient_,
                          .kvCacheClient = kvClient_,
                          .tables = tables_,
                          .chainTableToTables = {{kTableId(), tables_}},
                          .nodeId = storageNodeIds_.front(),
                          .hostname = "gc-scanner-test",
                          .syncingDiskTracker = nullptr,
                          .previousTablesByChain = {},
                      },
                      pool,
                      stopping,
                      now,
                      now,
                      GcScanner::Callbacks{
                          .traceLogCb = [](const GcWorkerEventTrace &) {},
                          .getChainStatus = [&](flat::ChainId) { return status_; },
                          .tryMarkInProgress = [&](flat::ChainId cid) { return inProgress.insert(cid).second; },
                          .clearInProgress = [&](flat::ChainId cid) { inProgress.erase(cid); },
                          .diskStatusCb = [&](std::vector<GcDiskStatus> disks) { publishedDisks = std::move(disks); },
                          .processBlobChangeLog = {},
                      });
    folly::coro::blockingWait(scanner.scan());
  };
  auto listBlobs = [&]() {
    return folly::coro::blockingWait(kvClient_->listBlobs(tables_.front(), firstChainId_, std::nullopt, 100));
  };

  // A 2 KiB override with a 50% watermark retains four 256-byte blobs.
  runScanner();
  auto before = listBlobs();
  ASSERT_OK(before);
  EXPECT_EQ(before->blobs.size(), 4u);
  auto firstSummary = status_->copy();
  ASSERT_TRUE(firstSummary.lastError.empty());
  ASSERT_EQ(firstSummary.capacityLimit, 2048u);
  ASSERT_FALSE(publishedDisks.empty());
  auto physicalDisks = publishedDisks;

  // A 1 KiB override with a 50% watermark evicts two 256-byte blobs.
  ASSERT_OK(config_.atomicallyUpdate(std::string_view{"disk_capacity_override = '1KB'"}, /*isHotUpdate=*/true));
  runScanner();

  ASSERT_EQ(publishedDisks.size(), physicalDisks.size());
  for (const auto &disk : publishedDisks) {
    auto original = std::find_if(physicalDisks.begin(), physicalDisks.end(), [&](const auto &previous) {
      return previous.nodeId == disk.nodeId && previous.diskIndex == disk.diskIndex;
    });
    ASSERT_NE(original, physicalDisks.end());
    EXPECT_EQ(disk.diskCapacity, original->diskCapacity);
    ASSERT_EQ(disk.chains.size(), 1u);
    EXPECT_EQ(disk.chains.front().capacityLimit, 1024u);
  }
  auto summary = status_->copy();
  ASSERT_TRUE(summary.lastError.empty());
  EXPECT_EQ(summary.capacityLimit, 1024u);
  EXPECT_EQ(summary.evictedBlobs, 2u);
  EXPECT_EQ(summary.evictedSize, 512u);
  auto after = listBlobs();
  ASSERT_OK(after);
  EXPECT_EQ(after->blobs.size(), 2u);
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
