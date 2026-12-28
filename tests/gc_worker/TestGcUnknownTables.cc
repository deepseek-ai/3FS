#include <algorithm>
#include <atomic>
#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCachePrefixIndex.h"
#include "client/mgmtd/MgmtdClient.h"
#include "gc_worker/service/GcChainProcessor.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::gc_worker::server {
namespace {

using namespace hf3fs::kvcache;

class GcRoutingStubFactory : public client::MgmtdClient::MgmtdStubFactory {
 public:
  GcRoutingStubFactory(std::shared_ptr<flat::RoutingInfo> routing, net::Address address)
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

class GcUnknownTablesTest : public test::UnitTestFabric, public ::testing::Test {
 protected:
  GcUnknownTablesTest()
      : UnitTestFabric(test::SystemSetupConfig{128_KB,
                                               1 /*numChains*/,
                                               2 /*numReplicas*/,
                                               2 /*numStorageNodes*/,
                                               {folly::fs::temp_directory_path()}}) {}

  static std::vector<KvTableConfig> tableConfigs(const std::vector<String> &names) {
    std::vector<KvTableConfig> tables;
    for (const auto &name : names) {
      KvTableConfig table;
      table.set_name(name);
      table.set_chains_per_tree(1);
      table.set_cr_chain_table_id(kTableId());
      table.set_cr_chain_table_version(flat::ChainTableVersion(1));
      tables.push_back(std::move(table));
    }
    return tables;
  }

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    clientConfig_.retry().set_max_retry_time(1_s);

    ASSERT_TRUE(writerConfig_.set_table_configs(tableConfigs({"known", "known0", "known00", "unknown"})));
    writer_ = std::make_unique<KvCacheClient>(writerConfig_, clientConfig_, *mgmtdForClient_);
    ASSERT_OK(writer_->start(folly::getKeepAliveToken(&requestExe_)));

    // The absent high table makes the first unknown-table page empty but resumable.
    ASSERT_NO_FATAL_FAILURE(setKnownTables({"known", "zzz"}));
    gcClient_ = std::make_unique<KvCacheClient>(config_.kvcache_client(), clientConfig_, *mgmtdForClient_);
    ASSERT_OK(gcClient_->start(folly::getKeepAliveToken(&requestExe_)));
    config_.set_gc_list_batch_size(1);
    config_.set_gc_scan_batch_size(1);
    config_.set_gc_delete_batch_size(1);
    // Most tests below assume one blob per remove batch; keep the time-of-day
    // rule out of the way and let the window test enable it explicitly.
    config_.gc_delete_batch_window().set_enable(false);
    config_.set_gc_watermark_ratio(1.0);
    config_.set_hotspot_evict_threshold(0_B);
    config_.set_hotspot_topk(10);

    auto routing = std::make_shared<flat::RoutingInfo>(*getRoutingInfo());
    for (auto &[_, node] : routing->nodes) {
      node.app.hostname = "gc-unknown-tables-test";
      node.status = flat::NodeStatus::HEARTBEAT_CONNECTED;
    }
    auto address = net::Address::from("127.0.0.1:19099").value();
    locatorMgmtdConfig_.set_mgmtd_server_addresses({address});
    locatorMgmtd_ = std::make_shared<client::MgmtdClient>("",
                                                          std::make_unique<GcRoutingStubFactory>(routing, address),
                                                          locatorMgmtdConfig_);
    folly::coro::blockingWait(locatorMgmtd_->start(&requestExe_, false));
    ASSERT_OK(folly::coro::blockingWait(locatorMgmtd_->refreshRoutingInfo(true)));
    locator_ = std::make_unique<GcChainLocator>(locatorMgmtd_, "gc-unknown-tables-test");
    ASSERT_TRUE(locator_->isGcOwnerLocal(firstChainId_));
    ASSERT_EQ(locator_->getServingTargetIds(firstChainId_).size(), 2u);
    status_ = std::make_shared<folly::Synchronized<GcChainSummary>>();
  }

  void TearDown() override {
    locator_.reset();
    if (locatorMgmtd_) {
      folly::coro::blockingWait(locatorMgmtd_->stop());
      locatorMgmtd_.reset();
    }
    if (gcClient_) {
      gcClient_->stop();
      gcClient_.reset();
    }
    if (writer_) {
      writer_->stop();
      writer_.reset();
    }
    tearDownStorageSystem();
  }

  void setKnownTables(std::vector<String> names) {
    toml::array tables;
    for (const auto &table : tableConfigs(names)) tables.push_back(table.toToml());
    toml::table update;
    update.insert("table_configs", std::move(tables));
    ASSERT_OK(config_.kvcache_client().update(update, /*isHotUpdate=*/true));
    knownTables_ = std::move(names);
  }

  void writeBlob(const String &table, const KvBlobKey &key, uint64_t size, const String &type = "block") {
    std::vector<uint8_t> data(size, 0x5a);
    auto buffer = net::RDMABuf::createFromUserBuffer(data.data(), data.size());
    TagsMap attrs(std::vector<TagsMap::value_type>{{"user", "API_test_user"}, {"type", type}});
    KvBlobUpdate update(key, buffer, size, std::nullopt, std::move(attrs));
    auto results = folly::coro::blockingWait(writer_->write(table, {&update, 1}));
    ASSERT_EQ(results.size(), 1u);
    ASSERT_OK(results[0]);
    EXPECT_EQ(results[0]->meta.storageType, StorageType::CR);
  }

  void accessOnTail(const String &table, const KvBlobKey &key) {
    auto id = getKvChunkId(blobKeyToChunkId(makePhysicalKey(table, key.key)), KvMetaChunk);
    auto read = storageClient_->createReadIO(firstChainId_, id, 0, 4_KB, nullptr, nullptr);
    read.readFlags = storage::ReadFlags::UPDATE_ACCESS_TS_PRIMARY;
    read.preferredTargetId = replicaChains_.at(firstChainId_).servingTargets.back().targetId;
    ASSERT_OK(folly::coro::blockingWait(storageClient_->batchRead({&read, 1}, flat::UserInfo{})));
    ASSERT_OK(read.result.lengthInfo);
  }

  std::vector<KvBlobInfo> listBlobs(const String &table, std::optional<flat::TargetId> target = std::nullopt) {
    std::vector<KvBlobInfo> blobs;
    std::optional<ListCursor> cursor;
    auto targets = target ? std::vector<flat::TargetId>{*target} : std::vector<flat::TargetId>{};
    for (size_t page = 0; page < 20; ++page) {
      auto result = folly::coro::blockingWait(writer_->listBlobs(table, firstChainId_, cursor, 1, targets));
      if (!result) {
        ADD_FAILURE() << result.error().describe();
        return blobs;
      }
      for (auto &blob : result->blobs) blobs.push_back(std::move(blob));
      if (!result->nextCursor) return blobs;
      cursor = std::move(result->nextCursor);
    }
    ADD_FAILURE() << "listBlobs did not finish";
    return blobs;
  }

  GcChainSummary processChain(std::function<void(const GcWorkerEventTrace &)> traceLogCb = {},
                              std::shared_ptr<const std::atomic<bool>> stopping = {},
                              std::shared_ptr<std::vector<BlobChangeLog>> changes = {}) {
    GcContext context;
    context.nodeId = storageNodeIds_.front();
    context.traceLogCb = traceLogCb ? std::move(traceLogCb) : [](const GcWorkerEventTrace &) {};
    context.chainStatus = status_;
    context.stopping = std::move(stopping);
    context.blobChangeLog = std::move(changes);
    context.currentWorkerGcTime = UtcClock::now();
    GcChainProcessor processor(*gcClient_, knownTables_, *locator_, config_, std::move(context));
    folly::coro::blockingWait(processor.processChain(firstChainId_, 1_MB));
    auto summary = status_->copy();
    EXPECT_TRUE(summary.lastError.empty()) << summary.lastError;
    EXPECT_EQ(summary.state, GcChainState::IDLE);
    return summary;
  }

  static const GcTableStats *findTable(const GcChainSummary &summary, const String &name) {
    for (const auto &table : summary.tableStats) {
      if (table.table == name) return &table;
    }
    return nullptr;
  }

  static void expectConstantDistribution(const Distribution &distribution, float expected) {
    EXPECT_FLOAT_EQ(distribution.min, expected);
    EXPECT_FLOAT_EQ(distribution.p25, expected);
    EXPECT_FLOAT_EQ(distribution.p50, expected);
    EXPECT_FLOAT_EQ(distribution.p75, expected);
    EXPECT_FLOAT_EQ(distribution.p90, expected);
    EXPECT_FLOAT_EQ(distribution.p99, expected);
    EXPECT_FLOAT_EQ(distribution.max, expected);
  }

  KvCacheClientConfig writerConfig_;
  GcWorkerConfig config_;
  std::vector<String> knownTables_;
  std::unique_ptr<KvCacheClient> writer_;
  std::unique_ptr<KvCacheClient> gcClient_;
  client::MgmtdClient::Config locatorMgmtdConfig_;
  std::shared_ptr<client::MgmtdClient> locatorMgmtd_;
  std::unique_ptr<GcChainLocator> locator_;
  ChainStatusPtr status_;
};

TEST_F(GcUnknownTablesTest, UnknownTablesHaveCompleteStatsAcrossPagesAndReplicas) {
  const KvBlobKey root("blob-a", "blob-a", 0);
  const KvBlobKey child("blob-b", "blob-a", 1);
  ASSERT_NO_FATAL_FAILURE(writeBlob("known", root, 128));
  ASSERT_NO_FATAL_FAILURE(writeBlob("known0", root, 1024, "state"));
  ASSERT_NO_FATAL_FAILURE(writeBlob("known0", child, 2048));
  ASSERT_NO_FATAL_FAILURE(writeBlob("known00", root, 512));

  auto firstPage = folly::coro::blockingWait(gcClient_->listUnknownTableBlobs(firstChainId_, std::nullopt, 1));
  ASSERT_OK(firstPage);
  EXPECT_TRUE(firstPage->blobs.empty());
  ASSERT_TRUE(firstPage->nextCursor);

  // Creation/access timestamps have second granularity. Only the tail is read,
  // so positive reuse ages and counts must come from the replica merge phase.
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  constexpr uint32_t numAccesses = 2;
  for (uint32_t i = 0; i < numAccesses; ++i) {
    ASSERT_NO_FATAL_FAILURE(accessOnTail("known0", root));
    ASSERT_NO_FATAL_FAILURE(accessOnTail("known0", child));
  }
  const auto &targets = replicaChains_.at(firstChainId_).servingTargets;
  auto head = listBlobs("known0", targets.front().targetId);
  ASSERT_EQ(head.size(), 2u);

  // Reads update the engine's cache immediately, but listBlobs sees access
  // statistics only after the background writer persists them. Wait for both
  // reads, not just a positive count, so GC and these expectations use the same
  // completed updates. Listing itself does not advance the access statistics.
  std::vector<KvBlobInfo> tail;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (true) {
    tail = listBlobs("known0", targets.back().targetId);
    ASSERT_EQ(tail.size(), 2u);
    if (std::all_of(tail.begin(), tail.end(), [&](const auto &blob) {
          return blob.meta.accessCount == numAccesses &&
                 blob.meta.accessTimestamp.primaryTs() > blob.meta.createTime.toSeconds();
        })) {
      break;
    }
    ASSERT_LT(std::chrono::steady_clock::now(), deadline)
        << "Tail access updates were not visible after " << numAccesses
        << " reads per blob: counts=" << tail[0].meta.accessCount << "," << tail[1].meta.accessCount
        << "; primary timestamps=" << tail[0].meta.accessTimestamp.primaryTs() << ","
        << tail[1].meta.accessTimestamp.primaryTs();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  for (size_t i = 0; i < tail.size(); ++i) {
    ASSERT_EQ(head[i].key.key, tail[i].key.key);
    ASSERT_GT(tail[i].meta.accessCount, head[i].meta.accessCount);
    ASSERT_GT(tail[i].meta.accessTimestamp.primaryTs(), tail[i].meta.createTime.toSeconds());
  }

  auto summary = processChain();
  ASSERT_TRUE(summary.lastError.empty());
  EXPECT_EQ(summary.totalBlobs, 4u);
  EXPECT_EQ(summary.totalSize, 128u + 1024u + 2048u + 512u);
  EXPECT_EQ(summary.evictedBlobs, 0u);
  auto stats = findTable(summary, "known0");
  ASSERT_NE(stats, nullptr);
  EXPECT_EQ(stats->blobCount, 2u);
  EXPECT_EQ(stats->totalSize, 3072u);
  ASSERT_EQ(stats->blobCountBySize.size(), 2u);
  EXPECT_EQ(stats->blobCountBySize.at(1024), 1u);
  EXPECT_EQ(stats->blobCountBySize.at(2048), 1u);
  auto primary0 = tail[0].meta.accessTimestamp.primaryTs();
  auto primary1 = tail[1].meta.accessTimestamp.primaryTs();
  EXPECT_EQ(stats->oldestAccessTime, UtcTime::fromSeconds(std::min(primary0, primary1)));
  EXPECT_EQ(stats->newestAccessTime, UtcTime::fromSeconds(std::max(primary0, primary1)));

  ASSERT_EQ(stats->hotspots.size(), 1u);
  const auto &hotspot = stats->hotspots.front();
  EXPECT_EQ(hotspot.root, root.root);
  EXPECT_EQ(hotspot.user, "API_test_user");
  EXPECT_EQ(hotspot.blobCount, 2u);
  EXPECT_EQ(hotspot.totalSize, 3072u);
  ASSERT_EQ(tail[0].meta.accessCount, tail[1].meta.accessCount);
  expectConstantDistribution(hotspot.accessCountDistribution, tail[0].meta.accessCount);
  EXPECT_FLOAT_EQ(hotspot.zeroAccessCountRatio, 0);
  expectConstantDistribution(stats->accessCountDistribution, tail[0].meta.accessCount);
  EXPECT_FLOAT_EQ(stats->zeroAccessCountRatio, 0);
  EXPECT_EQ(stats->accessCountSamples, 2u);
  EXPECT_FLOAT_EQ(hotspot.ageDistribution.min, summary.scanStartTime.toSeconds() - std::max(primary0, primary1));
  EXPECT_FLOAT_EQ(hotspot.ageDistribution.max, summary.scanStartTime.toSeconds() - std::min(primary0, primary1));
  auto reuse0 = primary0 - tail[0].meta.createTime.toSeconds();
  auto reuse1 = primary1 - tail[1].meta.createTime.toSeconds();
  EXPECT_FLOAT_EQ(stats->reuseAgeDistribution.min, std::min(reuse0, reuse1));
  EXPECT_FLOAT_EQ(stats->reuseAgeDistribution.max, std::max(reuse0, reuse1));
  for (const auto &blob : tail) {
    if (blob.key.key == root.key) {
      expectConstantDistribution(stats->stateReuseAgeDistribution,
                                 blob.meta.accessTimestamp.primaryTs() - blob.meta.createTime.toSeconds());
    }
  }
  auto shadowStats = findTable(summary, "known00");
  ASSERT_NE(shadowStats, nullptr);
  EXPECT_EQ(shadowStats->blobCount, 1u);
  EXPECT_EQ(shadowStats->totalSize, 512u);
  ASSERT_EQ(shadowStats->hotspots.size(), 1u);
  // Identical logical keys in different physical tables must not share access counts.
  expectConstantDistribution(shadowStats->hotspots.front().accessCountDistribution, 0);
  expectConstantDistribution(shadowStats->accessCountDistribution, 0);
  EXPECT_FLOAT_EQ(shadowStats->hotspots.front().zeroAccessCountRatio, 1);
  EXPECT_FLOAT_EQ(shadowStats->zeroAccessCountRatio, 1);
  EXPECT_EQ(shadowStats->accessCountSamples, 1u);
}

TEST_F(GcUnknownTablesTest, UndefinedRuleOptInDeletesUnknownAndRetainsConfiguredVirtualTable) {
  const KvBlobKey key("blob-a", "blob-a", 0);
  ASSERT_NO_FATAL_FAILURE(writeBlob("known", key, 128));
  ASSERT_NO_FATAL_FAILURE(writeBlob("known0", key, 256));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", key, 512));

  VirtualTableMappingConfig mapping;
  mapping.set_source_table_names({"known"});
  mapping.set_virtual_table_name("virtual_known");
  mapping.set_user_id_prefixes({"API_"});
  ASSERT_TRUE(config_.set_virtual_table_mappings({mapping}));
  config_.set_enable_evict(true);
  GcRuleConfig rule;
  rule.set_capacity_ratio(0.0);
  ASSERT_FALSE(rule.match_undefined_tables());
  ASSERT_TRUE(config_.set_gc_rules({rule}));

  auto retained = processChain();
  ASSERT_TRUE(retained.lastError.empty());
  EXPECT_EQ(retained.totalBlobs, 3u);
  EXPECT_EQ(retained.evictedBlobs, 0u);
  EXPECT_EQ(listBlobs("known").size(), 1u);
  EXPECT_EQ(listBlobs("known0").size(), 1u);
  EXPECT_EQ(listBlobs("unknown").size(), 1u);
  ASSERT_NE(findTable(retained, "virtual_known"), nullptr);
  ASSERT_NE(findTable(retained, "known0"), nullptr);
  ASSERT_NE(findTable(retained, "unknown"), nullptr);

  rule.set_match_undefined_tables(true);
  ASSERT_TRUE(config_.set_gc_rules({rule}));
  auto evicted = processChain();
  ASSERT_TRUE(evicted.lastError.empty());
  EXPECT_EQ(evicted.totalBlobs, 3u);
  EXPECT_EQ(evicted.evictedBlobs, 2u);
  EXPECT_EQ(evicted.evictedSize, 256u + 512u);
  EXPECT_EQ(evicted.skippedBlobs, 0u);
  EXPECT_EQ(listBlobs("known").size(), 1u);
  EXPECT_TRUE(listBlobs("known0").empty());
  EXPECT_TRUE(listBlobs("unknown").empty());
  auto known = findTable(evicted, "virtual_known");
  ASSERT_NE(known, nullptr);
  EXPECT_EQ(known->blobCount, 1u);
  EXPECT_EQ(known->totalSize, 128u);
  for (const auto &name : {"known0", "unknown"}) {
    auto deleted = findTable(evicted, name);
    ASSERT_NE(deleted, nullptr);
    EXPECT_EQ(deleted->blobCount, 0u);
    EXPECT_EQ(deleted->totalSize, 0u);
    EXPECT_TRUE(deleted->blobCountBySize.empty());
    ASSERT_EQ(deleted->hotspots.size(), 1u);
    EXPECT_EQ(deleted->hotspots.front().blobCount, 1u);
  }

  auto nextScan = processChain();
  EXPECT_EQ(nextScan.totalBlobs, 1u);
  EXPECT_EQ(nextScan.evictedBlobs, 0u);
  EXPECT_EQ(findTable(nextScan, "known0"), nullptr);
  EXPECT_EQ(findTable(nextScan, "unknown"), nullptr);
}

TEST_F(GcUnknownTablesTest, EmptyTableConfigStillDiscoversAndReportsAllBlobs) {
  ASSERT_NO_FATAL_FAILURE(setKnownTables({}));
  const KvBlobKey key("blob-a", "blob-a", 0);
  ASSERT_NO_FATAL_FAILURE(writeBlob("known", key, 128));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", key, 512));
  ASSERT_TRUE(config_.kvcache_client().table_configs().empty());

  auto chains = locator_->getLocalHeadChains(*locatorMgmtd_->getRoutingInfo()->raw());
  ASSERT_EQ(chains.size(), 1u);
  EXPECT_EQ(chains.front(), firstChainId_);
  auto summary = processChain();
  ASSERT_TRUE(summary.lastError.empty());
  EXPECT_EQ(summary.totalBlobs, 2u);
  EXPECT_EQ(summary.totalSize, 640u);
  EXPECT_EQ(summary.evictedBlobs, 0u);
  ASSERT_EQ(summary.tableStats.size(), 2u);
  for (const auto &name : {"known", "unknown"}) {
    auto stats = findTable(summary, name);
    ASSERT_NE(stats, nullptr);
    EXPECT_EQ(stats->blobCount, 1u);
    ASSERT_EQ(stats->hotspots.size(), 1u);
    EXPECT_EQ(stats->hotspots.front().root, key.root);
    EXPECT_EQ(stats->hotspots.front().user, "API_test_user");
  }
}

TEST_F(GcUnknownTablesTest, ImplicitPoliciesSkipUnknownAndExplicitCapacityIsShared) {
  const KvBlobKey key("blob-a", "blob-a", 0);
  ASSERT_NO_FATAL_FAILURE(writeBlob("known", key, 128));
  ASSERT_NO_FATAL_FAILURE(writeBlob("known0", key, 256));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", key, 256));
  config_.set_enable_evict(true);
  config_.set_gc_watermark_ratio(0.0);
  config_.set_hotspot_evict_threshold(1_B);

  auto implicit = processChain();
  ASSERT_TRUE(implicit.lastError.empty());
  EXPECT_EQ(implicit.totalBlobs, 3u);
  EXPECT_EQ(implicit.evictedBlobs, 1u);
  EXPECT_EQ(implicit.evictedSize, 128u);
  EXPECT_TRUE(listBlobs("known").empty());
  EXPECT_EQ(listBlobs("known0").size(), 1u);
  EXPECT_EQ(listBlobs("unknown").size(), 1u);

  // One rule has a 256-byte budget shared across both 256-byte unknown tables.
  // Applying it independently per table would incorrectly retain both blobs.
  GcRuleConfig rule;
  rule.set_match_undefined_tables(true);
  rule.set_capacity_ratio(256.0 / static_cast<double>(1_MB));
  ASSERT_TRUE(config_.set_gc_rules({rule}));
  auto explicitRule = processChain();
  ASSERT_TRUE(explicitRule.lastError.empty());
  EXPECT_EQ(explicitRule.totalBlobs, 2u);
  EXPECT_EQ(explicitRule.evictedBlobs, 1u);
  EXPECT_EQ(explicitRule.evictedSize, 256u);
  EXPECT_EQ(explicitRule.skippedBlobs, 0u);
  EXPECT_EQ(listBlobs("known0").size() + listBlobs("unknown").size(), 1u);
}

TEST_F(GcUnknownTablesTest, EvictionSizeLimitKeepsUndeletedUnknownBlobsInTableStats) {
  const KvBlobKey root("blob-a", "blob-a", 0);
  ASSERT_NO_FATAL_FAILURE(writeBlob("known", root, 128));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", root, 256));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey("blob-b", root.root, 1), 256));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey("blob-c", root.root, 2), 256));
  config_.set_enable_evict(true);
  config_.set_gc_delete_batch_size(1);
  config_.set_gc_evict_size_limit_per_chain(256_B);
  GcRuleConfig rule;
  rule.set_match_undefined_tables(true);
  rule.set_capacity_ratio(0.0);
  ASSERT_TRUE(config_.set_gc_rules({rule}));

  auto before = listBlobs("unknown");
  ASSERT_EQ(before.size(), 3u);
  std::sort(before.begin(), before.end(), [](const auto &a, const auto &b) { return a.key.depth < b.key.depth; });
  KvCachePrefixIndex index;
  std::vector<storage::ChunkId> path;
  std::optional<KvCachePrefixIndex::Block> parent;
  for (const auto &blob : before) {
    path.push_back(blobKeyToChunkId(makePhysicalKey("unknown", blob.key.key)));
    KvCachePrefixIndex::Block block{path.back(), blob.meta.etag};
    ASSERT_TRUE(index.publish(block, parent ? &*parent : nullptr));
    parent = block;
  }
  ASSERT_EQ(index.match(path), 3u);
  auto changes = std::make_shared<std::vector<BlobChangeLog>>();
  std::vector<GcWorkerEventTrace> events;
  auto summary = processChain([&](const auto &event) { events.push_back(event); }, {}, changes);
  ASSERT_TRUE(summary.lastError.empty());
  EXPECT_FALSE(summary.deleteBoostActive);
  EXPECT_EQ(summary.deleteBoostEvictSizeLimit, 0u);
  EXPECT_EQ(summary.totalBlobs, 4u);
  EXPECT_EQ(summary.totalSize, 128u + 3u * 256u);
  EXPECT_EQ(summary.evictedBlobs, 1u);
  EXPECT_EQ(summary.evictedSize, 256u);
  EXPECT_EQ(summary.skippedBlobs, 0u);

  auto remaining = listBlobs("unknown");
  ASSERT_EQ(remaining.size(), 2u);
  auto stats = findTable(summary, "unknown");
  ASSERT_NE(stats, nullptr);
  // All three blobs violate the rule, but only one was actually removed.
  std::erase_if(*changes, [](const auto &change) { return !change.isEviction; });
  ASSERT_EQ(changes->size(), 1u);
  const auto &evicted = changes->front();
  EXPECT_EQ(evicted.table, "unknown");
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events.front().blobId, blobKeyToChunkId(makePhysicalKey("unknown", evicted.blobKey)));
  const auto it =
      std::find_if(before.begin(), before.end(), [&](const auto &b) { return b.key.key == evicted.blobKey; });
  ASSERT_NE(it, before.end());
  EXPECT_FALSE(events.front().etag.empty());
  EXPECT_EQ(events.front().etag, it->meta.etag);
  ASSERT_TRUE(index.invalidate(events.front().blobId, events.front().etag));
  EXPECT_EQ(index.match(path), it->key.depth);
  for (const auto &blob : remaining) EXPECT_NE(blob.key.key, evicted.blobKey);

  EXPECT_EQ(stats->blobCount, remaining.size());
  EXPECT_EQ(stats->totalSize, 512u);
  ASSERT_EQ(stats->blobCountBySize.size(), 1u);
  EXPECT_EQ(stats->blobCountBySize.at(256), 2u);
  auto access0 =
      latestAccessTime(remaining[0].meta.accessTimestamp, summary.scanStartTime, config_.secondary_ts_valid_duration());
  auto access1 =
      latestAccessTime(remaining[1].meta.accessTimestamp, summary.scanStartTime, config_.secondary_ts_valid_duration());
  EXPECT_EQ(stats->oldestAccessTime, std::min(access0, access1));
  EXPECT_EQ(stats->newestAccessTime, std::max(access0, access1));
  // Hotspots and their distributions describe the complete scan, before eviction.
  ASSERT_EQ(stats->hotspots.size(), 1u);
  EXPECT_EQ(stats->hotspots.front().root, root.root);
  EXPECT_EQ(stats->hotspots.front().blobCount, 3u);
  EXPECT_EQ(stats->hotspots.front().totalSize, 768u);

  EXPECT_EQ(listBlobs("known").size(), 1u);
  auto knownStats = findTable(summary, "known");
  ASSERT_NE(knownStats, nullptr);
  EXPECT_EQ(knownStats->blobCount, 1u);
  EXPECT_EQ(knownStats->totalSize, 128u);
}

TEST_F(GcUnknownTablesTest, ShutdownKeepsUndeletedCandidatesInTableStats) {
  const KvBlobKey root("blob-a", "blob-a", 0);
  ASSERT_NO_FATAL_FAILURE(writeBlob("known", root, 128));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", root, 256));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey("blob-b", root.root, 1), 256));
  ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey("blob-c", root.root, 2), 256));
  config_.set_enable_evict(true);
  config_.set_gc_delete_batch_size(1);
  GcRuleConfig rule;
  rule.set_match_undefined_tables(true);
  rule.set_capacity_ratio(0.0);
  ASSERT_TRUE(config_.set_gc_rules({rule}));

  auto stopping = std::make_shared<std::atomic<bool>>(false);
  auto summary =
      processChain([stopping](const GcWorkerEventTrace &) { stopping->store(true, std::memory_order_relaxed); },
                   stopping);

  EXPECT_TRUE(stopping->load(std::memory_order_relaxed));
  EXPECT_EQ(summary.totalBlobs, 4u);
  EXPECT_EQ(summary.totalSize, 128u + 3u * 256u);
  EXPECT_EQ(summary.evictedBlobs, 1u);
  EXPECT_EQ(summary.evictedSize, 256u);
  EXPECT_EQ(summary.skippedBlobs, 0u);

  auto remaining = listBlobs("unknown");
  ASSERT_EQ(remaining.size(), 2u);
  auto stats = findTable(summary, "unknown");
  ASSERT_NE(stats, nullptr);
  // Both remaining blobs were marked for deletion before the first RPC, but
  // shutdown left them unattempted; only the successful deletion is excluded.
  EXPECT_EQ(stats->blobCount, remaining.size());
  EXPECT_EQ(stats->totalSize, 512u);
  ASSERT_EQ(stats->blobCountBySize.size(), 1u);
  EXPECT_EQ(stats->blobCountBySize.at(256), 2u);
  auto access0 =
      latestAccessTime(remaining[0].meta.accessTimestamp, summary.scanStartTime, config_.secondary_ts_valid_duration());
  auto access1 =
      latestAccessTime(remaining[1].meta.accessTimestamp, summary.scanStartTime, config_.secondary_ts_valid_duration());
  EXPECT_EQ(stats->oldestAccessTime, std::min(access0, access1));
  EXPECT_EQ(stats->newestAccessTime, std::max(access0, access1));
  ASSERT_EQ(stats->hotspots.size(), 1u);
  EXPECT_EQ(stats->hotspots.front().blobCount, 3u);
  EXPECT_EQ(stats->hotspots.front().totalSize, 768u);

  EXPECT_EQ(listBlobs("known").size(), 1u);
  auto knownStats = findTable(summary, "known");
  ASSERT_NE(knownStats, nullptr);
  EXPECT_EQ(knownStats->blobCount, 1u);
  EXPECT_EQ(knownStats->totalSize, 128u);
}

TEST_F(GcUnknownTablesTest, BoostModeRampsUpDeletionForLargeBacklog) {
  const KvBlobKey root("blob-a", "blob-a", 0);
  ASSERT_NO_FATAL_FAILURE(writeBlob("known", root, 128));
  for (uint32_t depth = 1; depth <= 8; ++depth) {
    ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey(fmt::format("blob-{}", depth), root.root, depth), 256));
  }
  config_.set_enable_evict(true);
  config_.set_gc_delete_batch_size(1);
  config_.set_gc_evict_size_limit_per_chain(1024_B);
  auto &boost = config_.gc_delete_boost();
  boost.set_enable(true);
  boost.set_max_concurrency(2);
  boost.set_evict_size_limit_multiplier(1.0);
  GcRuleConfig rule;
  rule.set_match_undefined_tables(true);
  rule.set_capacity_ratio(0.0);
  ASSERT_TRUE(config_.set_gc_rules({rule}));

  auto summary = processChain();
  ASSERT_TRUE(summary.lastError.empty());
  // 8 * 256 B of delete candidates are 2x the 1 KiB budget, so boost engages and
  // scales the batch size from 1 to 2.  Two 2-blob batches fit the budget; the
  // remaining candidates are left for the next round.
  EXPECT_TRUE(summary.deleteBoostActive);
  EXPECT_EQ(summary.deleteBoostConcurrency, 2u);
  EXPECT_EQ(summary.deleteBoostBatchSize, 2u);
  EXPECT_EQ(summary.deleteBoostEvictSizeLimit, 1024u);
  EXPECT_EQ(summary.evictedBlobs, 4u);
  EXPECT_EQ(summary.evictedSize, 1024u);
  EXPECT_EQ(listBlobs("unknown").size(), 4u);
  EXPECT_EQ(listBlobs("known").size(), 1u);

  // The remaining backlog no longer exceeds the limit, so the next round runs
  // the normal serial path and clears it.
  auto next = processChain();
  ASSERT_TRUE(next.lastError.empty());
  EXPECT_FALSE(next.deleteBoostActive);
  EXPECT_EQ(next.deleteBoostBatchSize, 0u);
  EXPECT_EQ(next.deleteBoostConcurrency, 0u);
  EXPECT_EQ(next.deleteBoostEvictSizeLimit, 0u);
  EXPECT_EQ(next.evictedBlobs, 4u);
  EXPECT_EQ(next.evictedSize, 1024u);
  EXPECT_TRUE(listBlobs("unknown").empty());
}

TEST_F(GcUnknownTablesTest, BoostModeStaysOffWhenBacklogFitsBudget) {
  const KvBlobKey root("blob-a", "blob-a", 0);
  for (uint32_t depth = 1; depth <= 4; ++depth) {
    ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey(fmt::format("blob-{}", depth), root.root, depth), 256));
  }
  config_.set_enable_evict(true);
  config_.set_gc_delete_batch_size(1);
  config_.set_gc_evict_size_limit_per_chain(4096_B);
  auto &boost = config_.gc_delete_boost();
  boost.set_enable(true);
  boost.set_max_concurrency(4);
  GcRuleConfig rule;
  rule.set_match_undefined_tables(true);
  rule.set_capacity_ratio(0.0);
  ASSERT_TRUE(config_.set_gc_rules({rule}));

  auto summary = processChain();
  ASSERT_TRUE(summary.lastError.empty());
  EXPECT_FALSE(summary.deleteBoostActive);
  EXPECT_EQ(summary.deleteBoostBatchSize, 0u);
  EXPECT_EQ(summary.deleteBoostConcurrency, 0u);
  EXPECT_EQ(summary.deleteBoostEvictSizeLimit, 0u);
  EXPECT_EQ(summary.evictedBlobs, 4u);
  EXPECT_EQ(summary.evictedSize, 1024u);
  EXPECT_TRUE(listBlobs("unknown").empty());
}

TEST_F(GcUnknownTablesTest, BoostModeMultipliesEvictSizeLimit) {
  const KvBlobKey root("blob-a", "blob-a", 0);
  for (uint32_t depth = 1; depth <= 8; ++depth) {
    ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey(fmt::format("blob-{}", depth), root.root, depth), 256));
  }
  config_.set_enable_evict(true);
  config_.set_gc_delete_batch_size(1);
  config_.set_gc_evict_size_limit_per_chain(512_B);
  auto &boost = config_.gc_delete_boost();
  boost.set_enable(true);
  boost.set_max_concurrency(1);
  boost.set_evict_size_limit_multiplier(2.0);
  GcRuleConfig rule;
  rule.set_match_undefined_tables(true);
  rule.set_capacity_ratio(0.0);
  ASSERT_TRUE(config_.set_gc_rules({rule}));

  // 8 * 256 B > 512 B triggers boost; the backlog ratio is 4x but the batch
  // growth is capped at 2x, so each batch deletes 2 blobs.  The boosted budget
  // is 2 * 512 B = 1 KiB, so twice as many blobs as the plain limit are deleted
  // in this round.
  auto summary = processChain();
  ASSERT_TRUE(summary.lastError.empty());
  EXPECT_TRUE(summary.deleteBoostActive);
  EXPECT_EQ(summary.deleteBoostBatchSize, 2u);
  EXPECT_EQ(summary.deleteBoostConcurrency, 1u);
  EXPECT_EQ(summary.deleteBoostEvictSizeLimit, 1024u);
  EXPECT_EQ(summary.evictedBlobs, 4u);
  EXPECT_EQ(summary.evictedSize, 1024u);
  EXPECT_EQ(listBlobs("unknown").size(), 4u);

  // The remaining 1 KiB still exceeds the base 512 B trigger, so boost engages
  // again and clears the rest with the same doubled budget.
  auto next = processChain();
  ASSERT_TRUE(next.lastError.empty());
  EXPECT_TRUE(next.deleteBoostActive);
  EXPECT_EQ(next.deleteBoostEvictSizeLimit, 1024u);
  EXPECT_EQ(next.evictedBlobs, 4u);
  EXPECT_TRUE(listBlobs("unknown").empty());
}

TEST_F(GcUnknownTablesTest, BoostModeStartsFromWindowMultiplier) {
  const KvBlobKey root("blob-a", "blob-a", 0);
  for (uint32_t depth = 1; depth <= 8; ++depth) {
    ASSERT_NO_FATAL_FAILURE(writeBlob("unknown", KvBlobKey(fmt::format("blob-{}", depth), root.root, depth), 256));
  }
  config_.set_enable_evict(true);
  config_.set_gc_delete_batch_size(1);
  config_.set_gc_evict_size_limit_per_chain(1024_B);
  auto &boost = config_.gc_delete_boost();
  boost.set_enable(true);
  boost.set_max_concurrency(2);
  boost.set_evict_size_limit_multiplier(1.0);
  // A whole-day window keeps the test independent of the wall clock; the window
  // rule enlarges the base batch that boost mode scales.
  auto &window = config_.gc_delete_batch_window();
  window.set_enable(true);
  window.set_start_time("00:00");
  window.set_end_time("24:00");
  window.set_multiplier(4);
  GcRuleConfig rule;
  rule.set_match_undefined_tables(true);
  rule.set_capacity_ratio(0.0);
  ASSERT_TRUE(config_.set_gc_rules({rule}));

  // 8 * 256 B of delete candidates are 2x the 1 KiB budget, so boost engages with
  // a base batch of 1 * 4 = 4 blobs scaled by the capped 2x ratio, i.e. 8 blobs
  // per batch.  The first batch of a wave is always dispatched, so one batch
  // clears all eight candidates.
  auto summary = processChain();
  ASSERT_TRUE(summary.lastError.empty());
  EXPECT_TRUE(summary.deleteBoostActive);
  EXPECT_EQ(summary.deleteBoostBatchSize, 8u);
  EXPECT_EQ(summary.deleteBoostConcurrency, 2u);
  EXPECT_EQ(summary.deleteBoostEvictSizeLimit, 1024u);
  EXPECT_EQ(summary.evictedBlobs, 8u);
  EXPECT_EQ(summary.evictedSize, 2048u);
  EXPECT_TRUE(listBlobs("unknown").empty());

  // Nothing is left, so the next round has no delete candidates and never boosts.
  auto next = processChain();
  ASSERT_TRUE(next.lastError.empty());
  EXPECT_FALSE(next.deleteBoostActive);
  EXPECT_EQ(next.deleteBoostBatchSize, 0u);
  EXPECT_EQ(next.evictedBlobs, 0u);
  EXPECT_TRUE(listBlobs("unknown").empty());
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
