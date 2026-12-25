#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest.h>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#if HF3FS_ENABLE_GDR
#include <cuda_runtime_api.h>

#include "client/storage/gdr/CudaContext.h"
#endif

#include "client/kvcache/KvCacheClient.h"
#include "client/storage/StorageClient.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"

#define STACK_TRACE "\n" << folly::symbolizer::getStackTraceStr()

#undef ASSERT_OK
#define ASSERT_OK(code_to_run)                                                        \
  ASSERT_PRED1(                                                                       \
      [](const auto &_s) {                                                            \
        if (_s) return ::testing::AssertionSuccess();                                 \
        return ::testing::AssertionFailure() << _s.error().describe() << STACK_TRACE; \
      },                                                                              \
      code_to_run)

namespace hf3fs::testing {
namespace {

using namespace hf3fs::kvcache;

static const std::string kTestTable = "test";

void generateRandomData(std::vector<uint8_t> &buf, size_t length) {
  buf.resize(length);
  for (size_t i = 0; i < length; i++) {
    buf[i] = folly::Random::rand32();
  }
}

// Random CR data size: [1, 63KB] — below default 64KB EC threshold
size_t randomCRSize() { return folly::Random::rand32(1, 63 * 1024); }

// Random EC data size: [65KB, 1MB] — above default 64KB EC threshold
size_t randomECSize() { return folly::Random::rand32(65 * 1024, 1024 * 1024); }

// Calculate buffer size for EC write: fragmentLen * (k + m)
size_t ecBufSize(size_t dataSize, uint32_t k, uint32_t m) {
  auto fragmentLen = (size_t)(ALIGN_UPPER(dataSize, k) / k);
  return fragmentLen * (k + m);
}

struct ClientWithConfig {
  KvCacheClientConfig config;
  StorageClient::Config storageConfig;
  std::unique_ptr<KvCacheClient> client;
};

// ============================================================================
// KvCacheTestBase — shared members and init/destroy helpers
// ============================================================================

class KvCacheTestBase : public ::testing::Test {
 protected:
  static void initCluster(ClusterConfig &clusterConfig,
                          std::unique_ptr<Cluster> &cluster,
                          flat::ChainTableId &crTableId,
                          flat::ChainTableId &ecTableId,
                          std::vector<flat::ChainId> &crChains,
                          std::vector<flat::ChainId> &ecChains,
                          std::shared_ptr<client::fs::Client> &fsClient,
                          std::unique_ptr<KvCacheClient> &kvClient,
                          KvCacheClientConfig &kvConfig,
                          StorageClient::Config &storageConfig,
                          uint32_t crServers,
                          uint32_t ecData,
                          uint32_t ecParity,
                          uint32_t ecServers) {
    clusterConfig.set_num_storage_servers(crServers + ecServers);
    clusterConfig.set_num_disks_per_server(1);
    clusterConfig.set_disable_meta(true);

    cluster = std::make_unique<Cluster>(clusterConfig);
    ASSERT_OK(cluster->start());
    ASSERT_TRUE(cluster->waitStorageNodeStatus(cluster->nodeIds())) << STACK_TRACE;

    crTableId = flat::ChainTableId(kChainTableId);
    ecTableId = flat::ChainTableId(kChainTableId + 1);

    ASSERT_OK(cluster->createTargetsAndChainTable(crTableId,
                                                  2 /*num_targets_per_disk*/,
                                                  2 /*num_targets_per_chain*/,
                                                  {0, (int32_t)crServers}));
    // num_targets_per_disk=2 → ecServers*2 EC chains → 2 EC groups (ecServers == ecData+ecParity).
    // Multiple groups are needed to exercise per-blob EC group selection/collision/migration.
    ASSERT_OK(cluster->createTargetsAndChainTable(ecTableId,
                                                  2 /*num_targets_per_disk*/,
                                                  1 /*num_targets_per_chain*/,
                                                  {(int32_t)crServers, (int32_t)(crServers + ecServers)}));
    ASSERT_TRUE(cluster->waitStorageTargetStatus(cluster->targetIds())) << STACK_TRACE;

    crChains = cluster->chainIds(crTableId);
    ecChains = cluster->chainIds(ecTableId);

    // Server requires #CR groups == #EC groups. EC has ecChains/(k+m) groups; size the CR
    // group so the CR table splits into the same number of groups.
    const uint32_t numEcGroups = ecChains.size() / (ecData + ecParity);
    ASSERT_GE(numEcGroups, 2u) << "expected >= 2 EC groups, got " << ecChains.size() << " EC chains";
    ASSERT_EQ(crChains.size() % numEcGroups, 0u) << "CR chains not divisible into " << numEcGroups << " groups";
    const uint32_t crGroupSize = crChains.size() / numEcGroups;
    ASSERT_OK(cluster->createCrEcMapping(crTableId, ecTableId, crGroupSize, ecData, ecParity));

    fsClient = cluster->createFsClient();
    ASSERT_TRUE(fsClient);

    auto mgmtdClient = fsClient->mgmtd_client();

    kvConfig = KvCacheClientConfig();
    KvTableConfig tableConfig;
    tableConfig.set_name(kTestTable);
    tableConfig.set_chains_per_tree(4);
    tableConfig.set_cr_chain_table_id(crTableId);
    tableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
    enablePerBlobEc(tableConfig, ecTableId, ecData, ecParity);
    setTableConfig(kvConfig, kTestTable, tableConfig);
    storageConfig = createStorageConfig();
    kvClient = std::make_unique<KvCacheClient>(kvConfig, storageConfig, *mgmtdClient);
    ASSERT_OK(kvClient->start(folly::getGlobalCPUExecutor()));
  }

  static void destroyCluster(std::unique_ptr<KvCacheClient> &kvClient,
                             std::shared_ptr<client::fs::Client> &fsClient,
                             std::unique_ptr<Cluster> &cluster) {
    if (kvClient) {
      kvClient->stop();
    }
    kvClient.reset();
    if (fsClient) {
      fsClient->stop();
    }
    fsClient.reset();
    if (cluster) {
      cluster->stop();
    }
    cluster.reset();
  }

  static StorageClient::Config createStorageConfig() {
    auto config = StorageClient::Config();
    config.retry().set_init_wait_time(1_s);
    config.retry().set_max_wait_time(1_s);
    return config;
  }

  // Helper: set a single table config on KvCacheClientConfig
  static void setTableConfig(KvCacheClientConfig &config, const std::string &tableName, KvTableConfig &tc) {
    tc.set_name(tableName);
    ASSERT_TRUE(config.set_table_configs({tc}));
  }

  // Helper: apply the per-blob EC allocator to a KvTableConfig in test mode.
  // random_mode_select=true makes each write pick implicit vs per-blob at random (50%), so every
  // test that writes EC data naturally exercises both group sources — including cross-mode
  // overwrites of the same key. (ratio is set but bypassed while random_mode_select is on; it only
  // matters for tests that explicitly turn random_mode_select off.)
  static void enablePerBlobEc(KvTableConfig &tc, flat::ChainTableId ecTableId, uint32_t ecData, uint32_t ecParity) {
    auto &pb = tc.per_blob_ec_group();
    pb.set_enabled(true);
    pb.set_chain_table_id(ecTableId);
    pb.set_chain_table_version(flat::ChainTableVersion(1));
    pb.set_data_fragments(ecData);
    pb.set_parity_fragments(ecParity);
    pb.set_key_ratio(0.5);
    // Use random group selection in tests — independent of CR-group topology, so it works
    // regardless of how the test EC chain table is sized relative to the CR table.
    pb.set_random_group_id(true);
    // Random per-write mode selection is the test default: implicit/per-blob flip-flop across
    // writes and overwrites, so the deterministic two-level gate is not relied on in tests.
    pb.set_random_mode_select(true);
  }

  static void pickEcParams(uint32_t &ecData, uint32_t &ecParity, uint32_t &ecServers) {
    if (folly::Random::oneIn(2)) {
      ecData = 3;
      ecParity = 2;
    } else {
      ecData = 2;
      ecParity = 2;
    }
    ecServers = ecData + ecParity;
  }
};

// ============================================================================
// KvCacheClientTest — ordinary tests sharing one cluster (SetUpTestSuite)
// ============================================================================

class KvCacheClientTest : public KvCacheTestBase {
 protected:
  static void SetUpTestSuite() {
    crServers_ = 2;
    pickEcParams(ecData_, ecParity_, ecServers_);
    initCluster(clusterConfig_,
                cluster_,
                crTableId_,
                ecTableId_,
                crChains_,
                ecChains_,
                fsClient_,
                kvClient_,
                kvConfig_,
                storageConfig_,
                crServers_,
                ecData_,
                ecParity_,
                ecServers_);
  }

  static void TearDownTestSuite() { destroyCluster(kvClient_, fsClient_, cluster_); }

  static ClusterConfig clusterConfig_;
  static std::unique_ptr<Cluster> cluster_;
  static flat::ChainTableId crTableId_;
  static flat::ChainTableId ecTableId_;
  static std::vector<flat::ChainId> crChains_;
  static std::vector<flat::ChainId> ecChains_;
  static std::shared_ptr<client::fs::Client> fsClient_;
  static std::unique_ptr<KvCacheClient> kvClient_;
  static KvCacheClientConfig kvConfig_;
  static StorageClient::Config storageConfig_;
  static uint32_t crServers_;
  static uint32_t ecData_;
  static uint32_t ecParity_;
  static uint32_t ecServers_;
};

// Static member definitions
ClusterConfig KvCacheClientTest::clusterConfig_;
std::unique_ptr<Cluster> KvCacheClientTest::cluster_;
flat::ChainTableId KvCacheClientTest::crTableId_;
flat::ChainTableId KvCacheClientTest::ecTableId_;
std::vector<flat::ChainId> KvCacheClientTest::crChains_;
std::vector<flat::ChainId> KvCacheClientTest::ecChains_;
std::shared_ptr<client::fs::Client> KvCacheClientTest::fsClient_;
std::unique_ptr<KvCacheClient> KvCacheClientTest::kvClient_;
KvCacheClientConfig KvCacheClientTest::kvConfig_;
StorageClient::Config KvCacheClientTest::storageConfig_;
uint32_t KvCacheClientTest::crServers_;
uint32_t KvCacheClientTest::ecData_;
uint32_t KvCacheClientTest::ecParity_;
uint32_t KvCacheClientTest::ecServers_;

#if HF3FS_ENABLE_GDR
// Explicit opt-in: a misconfigured HCA / DMA-BUF must fail the hardware job,
// not silently turn an expected GPUDirect run into a skipped test.
TEST_F(KvCacheClientTest, GPUDirectRoundTrip) {
  auto enabled = std::getenv("HF3FS_TEST_GDR");
  if (!enabled || std::string_view(enabled) != "1") GTEST_SKIP() << "set HF3FS_TEST_GDR=1 on an NVIDIA/RDMA test host";
  ASSERT_EQ(cudaSetDevice(0), cudaSuccess);
  constexpr size_t poolBytes = 2 << 20;
  uint8_t *device = nullptr;
  ASSERT_EQ(cudaMalloc(reinterpret_cast<void **>(&device), poolBytes), cudaSuccess);
  SCOPE_EXIT { EXPECT_EQ(cudaFree(device), cudaSuccess); };
  cudaStream_t stream;
  ASSERT_EQ(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking), cudaSuccess);
  SCOPE_EXIT { EXPECT_EQ(cudaStreamDestroy(stream), cudaSuccess); };

  net::CudaContext::Registry registry;
  std::vector<uint8_t> host(poolBytes);
  EXPECT_FALSE(registry.registerBuffer(host.data(), host.size()));
  EXPECT_FALSE(registry.registerBuffer(device + 1, poolBytes - 1));
  auto registered = registry.registerBuffer(device, poolBytes);
  ASSERT_OK(registered);
  auto pool = std::move(*registered);
  ASSERT_TRUE(pool.isCuda());
  EXPECT_TRUE(pool.affinity().required);
  for (const auto &dev : net::IBDevice::all()) {
    EXPECT_EQ(pool.getMR(dev->id()) != nullptr, pool.affinity().allows(dev->id()));
    EXPECT_EQ(pool.toRemoteBuf().getRkey(dev->id()).has_value(), pool.affinity().allows(dev->id()));
  }
  {
    auto *ctx = pool.cuda();
    auto first = ctx->workspace(16385);
    ASSERT_OK(first);
    auto *initial = first->address();
    auto held = first->subrange(32, 1);
    *first = {};
    auto another = ctx->workspace(16385);
    ASSERT_OK(another);
    EXPECT_NE(another->address(), initial);
    held = {};
    auto reused = ctx->workspace(16385);
    ASSERT_OK(reused);
    EXPECT_EQ(reused->address(), initial);
    EXPECT_FALSE(ctx->workspace(257u << 20));
  }
  {
    auto bytes = pool.subrange(3, 32771);
    ASSERT_EQ(cudaMemsetAsync(bytes.address(), 0, bytes.size(), stream), cudaSuccess);
    ASSERT_EQ(cudaStreamSynchronize(stream), cudaSuccess);
    auto expected = ChecksumInfo::create(ChecksumType::CRC32C, host.data(), bytes.size());
    auto before = pool.cuda()->checksums({&bytes, 1});
    ASSERT_OK(before);
    EXPECT_EQ(before->front(), expected.value);
    ASSERT_EQ(cudaMemsetAsync(bytes.address() + 16384, 1, 1, stream), cudaSuccess);
    ASSERT_EQ(cudaStreamSynchronize(stream), cudaSuccess);
    auto after = pool.cuda()->checksums({&bytes, 1});
    ASSERT_OK(after);
    EXPECT_NE(after->front(), expected.value);
  }
  auto cpu = net::RDMABuf::createFromUserBuffer(host.data(), host.size());
  ASSERT_TRUE(cpu);
  const auto sentinel = uint8_t(0xa5);
  constexpr size_t offset = 257;
  for (auto [pull, verify] :
       {std::pair{false, true}, std::pair{true, true}, std::pair{false, false}, std::pair{true, false}}) {
    auto storage = createStorageConfig();
    storage.set_enable_batch_read_rdma_pull(pull);
    storage.set_max_inline_read_bytes(1_MB);
    storage.set_max_inline_write_bytes(1_MB);
    storage.traffic_control().set_merge_pending_read_batches(true);
    auto config = KvCacheClientConfig();
    config.set_read_cr_buffer_size(1_KB);
    config.set_ec_read_prefer_data_fragments(0.0);
    config.set_enable_checksum_on_read(verify);
    KvTableConfig tc;
    tc.set_chains_per_tree(4);
    tc.set_cr_chain_table_id(crTableId_);
    tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
    enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);
    setTableConfig(config, kTestTable, tc);
    KvCacheClient client(config, storage, *fsClient_->mgmtd_client());
    ASSERT_OK(client.start(folly::getGlobalCPUExecutor()));
    SCOPE_EXIT { client.stop(); };

    for (size_t size : {61u, 4099u, 65536u, 112641u, 450563u}) {
      auto gpu = pool.subrange(offset, size);
      std::vector<uint8_t> payload;
      generateRandomData(payload, size);
      auto reset = [&] {
        ASSERT_EQ(cudaMemsetAsync(device, sentinel, poolBytes, stream), cudaSuccess);
        ASSERT_EQ(cudaStreamSynchronize(stream), cudaSuccess);
      };
      for (bool writeGpu : {true, false}) {
        SCOPED_TRACE(fmt::format("pull={} verify={} writeGpu={} bytes={}", pull, verify, writeGpu, size));
        auto name = fmt::format("gdr-{}-{}-{}-{}", pull, verify, writeGpu, size);
        KvBlobKey key(name, name, 0);
        reset();
        std::copy(payload.begin(), payload.end(), host.begin());
        ASSERT_EQ(cudaMemcpyAsync(device + offset, host.data(), size, cudaMemcpyHostToDevice, stream), cudaSuccess);
        ASSERT_EQ(cudaStreamSynchronize(stream), cudaSuccess);
        KvBlobUpdate update(key, writeGpu ? gpu : cpu, size);
        auto writes = folly::coro::blockingWait(client.write(kTestTable, {&update, 1}));
        ASSERT_EQ(writes.size(), 1);
        ASSERT_OK(writes.front());
        if (writeGpu) {
          uint8_t guard;
          ASSERT_EQ(cudaMemcpy(&guard, device + offset + size, 1, cudaMemcpyDeviceToHost), cudaSuccess);
          EXPECT_EQ(guard, sentinel);
        }
        for (bool readGpu : {true, false}) {
          reset();
          std::fill(host.begin(), host.end(), 0);
          KvBlobReadReq req(key, readGpu ? gpu : cpu);
          auto reads = folly::coro::blockingWait(client.read(kTestTable, {&req, 1}, false));
          ASSERT_EQ(reads.size(), 1);
          ASSERT_OK(reads.front());
          ASSERT_TRUE(reads.front()->has_value());
          EXPECT_EQ((**reads.front()).dataLength, size);
          if (readGpu) {
            ASSERT_EQ(cudaMemcpyAsync(host.data(), device, poolBytes, cudaMemcpyDeviceToHost, stream), cudaSuccess);
            ASSERT_EQ(cudaStreamSynchronize(stream), cudaSuccess);
            EXPECT_EQ(host[offset - 1], sentinel);
            EXPECT_EQ(host[offset + size], sentinel);
          }
          EXPECT_EQ(memcmp(payload.data(), host.data() + (readGpu ? offset : 0), size), 0);
        }
      }
    }
  }
}
#endif

// Write a small blob (CR path), then read it back and verify data.
TEST_F(KvCacheClientTest, WriteCRThenRead) {
  std::vector<uint8_t> data;
  auto crSize = randomCRSize();
  generateRandomData(data, crSize);

  // Allocate buffer large enough for data
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  // Write
  KvBlobUpdate update(KvBlobKey("test-cr-blob", "test-cr-blob", 0), rdmaBuf, data.size());

  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // Verify write response
  auto &writeRsp = *writeResults[0];
  ASSERT_EQ(writeRsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(writeRsp.meta.length, data.size());
  ASSERT_FALSE(writeRsp.meta.etag.empty());
  ASSERT_FALSE(writeRsp.overwrittenMeta.has_value()) << "fresh write should not have overwrittenMeta";

  // Read
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("test-cr-blob", "test-cr-blob", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(rsp.meta.etag, writeRsp.meta.etag) << "read meta etag should match write response etag";
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);
}

// ============================================================================
// Zero-length blobs: a CR blob with meta.length == 0 has NO DataChunk, and is
// written / read without any data buffer.
// ============================================================================

// Write a zero-length blob (MetaChunk only) and read it back with no buffer.
TEST_F(KvCacheClientTest, WriteZeroLengthThenRead) {
  KvBlobKey key("zero-len-blob", "zero-len-blob", 0);
  // No data buffer at all — a zero-length blob must not require one.
  KvBlobUpdate update(key, net::RDMABuf{}, /*dataLength=*/0);

  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  auto &writeRsp = *writeResults[0];
  ASSERT_EQ(writeRsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(writeRsp.meta.length, 0u);
  ASSERT_FALSE(writeRsp.meta.etag.empty());
  ASSERT_FALSE(writeRsp.overwrittenMeta.has_value()) << "fresh write should not have overwrittenMeta";

  // Read with no buffer either.
  KvBlobReadReq readReq(key, net::RDMABuf{});
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value()) << "zero-length blob must be found, not treated as corruption";
  ASSERT_EQ((*readResults[0])->dataLength, 0u);
  ASSERT_EQ((*readResults[0])->meta.length, 0u);
  ASSERT_EQ((*readResults[0])->meta.etag, writeRsp.meta.etag);

  // Read again WITH a buffer — the realistic shape: a reader doesn't know in advance that the
  // blob is zero-length, so it typically brings a pooled buffer anyway.
  std::vector<uint8_t> readBufData(64 * 1024, 0xCD);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq bufReadReq(key, readBuf);
  auto bufReadResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&bufReadReq, 1}, false));
  ASSERT_EQ(bufReadResults.size(), 1u);
  ASSERT_OK(bufReadResults[0]);
  ASSERT_TRUE(bufReadResults[0]->has_value());
  ASSERT_EQ((*bufReadResults[0])->dataLength, 0u);

  // The blob must have no DataChunk — that is the whole point of the feature.
  auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, key));
  ASSERT_OK(inspectResult);
  ASSERT_TRUE(inspectResult->meta.has_value());
  ASSERT_EQ(inspectResult->meta->length, 0u);
  ASSERT_FALSE(inspectResult->dataResult.has_value()) << "zero-length blob must have no DataChunk";
}

// check (metaOnly read) on a zero-length blob.
TEST_F(KvCacheClientTest, WriteZeroLengthThenCheck) {
  KvBlobKey key("zero-len-check", "zero-len-check", 0);
  KvBlobUpdate update(key, net::RDMABuf{}, 0);

  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  KvBlobReadReq readReq(key, net::RDMABuf{});
  auto checkResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, /*metaOnly=*/true));
  ASSERT_EQ(checkResults.size(), 1u);
  ASSERT_OK(checkResults[0]);
  ASSERT_TRUE(checkResults[0]->has_value());
  ASSERT_EQ((*checkResults[0])->meta.length, 0u);
  ASSERT_EQ((*checkResults[0])->dataLength, 0u);
}

// Zero-length <-> non-empty overwrite round trip. The non-empty -> zero-length direction is the one
// that must drop the stale DataChunk, otherwise readCR trips its etag-mismatch DFATAL.
TEST_F(KvCacheClientTest, ZeroLengthOverwriteRoundTrip) {
  // Dedicated client: zero overwrite thresholds so back-to-back overwrites are never rejected.
  KvCacheClientConfig cfg;
  KvTableConfig tc;
  tc.set_chains_per_tree(4);
  tc.set_cr_chain_table_id(crTableId_);
  tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);
  tc.set_overwrite_existing_after(std::optional<Duration>(0_s));
  tc.set_overwrite_in_progress_after(std::optional<Duration>(0_s));
  setTableConfig(cfg, kTestTable, tc);
  auto storageCfg = createStorageConfig();
  auto client = std::make_unique<KvCacheClient>(cfg, storageCfg, *fsClient_->mgmtd_client());
  ASSERT_OK(client->start(folly::getGlobalCPUExecutor()));

  KvBlobKey key("zero-len-ow", "zero-len-ow", 0);

  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate nonEmpty(key, rdmaBuf, data.size());
  KvBlobUpdate zero(key, net::RDMABuf{}, 0);

  // 1) non-empty -> zero-length.
  auto wr1 = folly::coro::blockingWait(client->write(kTestTable, {&nonEmpty, 1}));
  ASSERT_OK(wr1[0]);
  ASSERT_EQ(wr1[0]->meta.length, data.size());

  auto wr2 = folly::coro::blockingWait(client->write(kTestTable, {&zero, 1}));
  ASSERT_OK(wr2[0]);
  ASSERT_EQ(wr2[0]->meta.length, 0u);
  ASSERT_TRUE(wr2[0]->overwrittenMeta.has_value());
  ASSERT_EQ(wr2[0]->overwrittenMeta->length, data.size());

  {
    auto inspectResult = folly::coro::blockingWait(client->inspect(kTestTable, key));
    ASSERT_OK(inspectResult);
    ASSERT_TRUE(inspectResult->meta.has_value());
    ASSERT_EQ(inspectResult->meta->length, 0u);
    ASSERT_FALSE(inspectResult->dataResult.has_value())
        << "stale DataChunk must be removed when overwritten by a zero-length blob";
  }

  KvBlobReadReq zeroReadReq(key, net::RDMABuf{});
  auto rd1 = folly::coro::blockingWait(client->read(kTestTable, {&zeroReadReq, 1}, false));
  ASSERT_OK(rd1[0]);
  ASSERT_TRUE(rd1[0]->has_value());
  ASSERT_EQ((*rd1[0])->dataLength, 0u);

  // 2) zero-length -> non-empty: data must come back intact.
  auto wr3 = folly::coro::blockingWait(client->write(kTestTable, {&nonEmpty, 1}));
  ASSERT_OK(wr3[0]);
  ASSERT_EQ(wr3[0]->meta.length, data.size());
  ASSERT_TRUE(wr3[0]->overwrittenMeta.has_value());
  ASSERT_EQ(wr3[0]->overwrittenMeta->length, 0u);

  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(key, readBuf);
  auto rd2 = folly::coro::blockingWait(client->read(kTestTable, {&readReq, 1}, false));
  ASSERT_OK(rd2[0]);
  ASSERT_TRUE(rd2[0]->has_value());
  ASSERT_EQ((*rd2[0])->dataLength, data.size());
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);

  // 3) zero-length -> zero-length: the DataChunk removal must stay a harmless no-op.
  auto wr4 = folly::coro::blockingWait(client->write(kTestTable, {&zero, 1}));
  ASSERT_OK(wr4[0]);
  ASSERT_EQ(wr4[0]->meta.length, 0u);

  {
    auto inspectResult = folly::coro::blockingWait(client->inspect(kTestTable, key));
    ASSERT_OK(inspectResult);
    ASSERT_TRUE(inspectResult->meta.has_value());
    ASSERT_FALSE(inspectResult->dataResult.has_value());
  }

  client->stop();
}

// Removing a zero-length blob: the unconditional DataChunk delete must be a no-op. removeCR has a
// FATAL if that delete fails, so this also locks in the storage engine's dummy-delete semantics.
TEST_F(KvCacheClientTest, RemoveZeroLength) {
  KvBlobKey key("rm-zero-len", "rm-zero-len", 0);
  KvBlobUpdate update(key, net::RDMABuf{}, 0);

  {
    // Limit fault injection to the write: a retried delete may return no removedMeta.
    FAULT_INJECTION_SET(5, 2);
    auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    ASSERT_EQ(wr.size(), 1u);
    ASSERT_OK(wr[0]);
  }

  KvBlobKey removeKey = key;
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);
  ASSERT_TRUE(rmResults[0]->removedMeta.has_value());
  ASSERT_EQ(rmResults[0]->removedMeta->length, 0u);

  KvBlobReadReq readReq(key, net::RDMABuf{});
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

// A batch mixing zero-length and non-empty blobs must handle each independently.
TEST_F(KvCacheClientTest, ZeroLengthBatchMixed) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  std::vector<KvBlobUpdate> updates;
  updates.emplace_back(KvBlobKey("mix-zero-1", "mix-zero-1", 0), net::RDMABuf{}, 0);
  updates.emplace_back(KvBlobKey("mix-data", "mix-data", 0), rdmaBuf, data.size());
  updates.emplace_back(KvBlobKey("mix-zero-2", "mix-zero-2", 0), net::RDMABuf{}, 0);

  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {updates.data(), updates.size()}));
  ASSERT_EQ(writeResults.size(), 3u);
  for (auto &r : writeResults) {
    ASSERT_OK(r);
  }
  ASSERT_EQ(writeResults[0]->meta.length, 0u);
  ASSERT_EQ(writeResults[1]->meta.length, data.size());
  ASSERT_EQ(writeResults[2]->meta.length, 0u);

  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  std::vector<KvBlobReadReq> readReqs;
  readReqs.emplace_back(KvBlobKey("mix-zero-1", "mix-zero-1", 0), net::RDMABuf{});
  readReqs.emplace_back(KvBlobKey("mix-data", "mix-data", 0), readBuf);
  readReqs.emplace_back(KvBlobKey("mix-zero-2", "mix-zero-2", 0), net::RDMABuf{});

  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {readReqs.data(), readReqs.size()}, false));
  ASSERT_EQ(readResults.size(), 3u);
  for (auto &r : readResults) {
    ASSERT_OK(r);
    ASSERT_TRUE(r->has_value());
  }
  ASSERT_EQ((*readResults[0])->dataLength, 0u);
  ASSERT_EQ((*readResults[1])->dataLength, data.size());
  ASSERT_EQ((*readResults[2])->dataLength, 0u);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);
}

// read_cr_buffer_size > 0 makes readImpl speculatively read the DataChunk. Two zero-length cases:
// with an empty buffer the probe must be skipped (probeLen = min(4KB, 0) = 0, not fed an empty
// RDMABuf); with a real buffer the probe IS issued, hits the missing DataChunk (readCR tolerates
// kChunkNotFound and sets dataResult = nullopt), and readImpl must short-circuit on
// meta.length == 0 instead of reporting corruption.
TEST_F(KvCacheClientTest, ZeroLengthReadWithProbe) {
  KvCacheClientConfig cfg;
  KvTableConfig tc;
  tc.set_chains_per_tree(4);
  tc.set_cr_chain_table_id(crTableId_);
  tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);
  tc.set_read_cr_buffer_size(4_KB);
  setTableConfig(cfg, kTestTable, tc);
  auto storageCfg = createStorageConfig();
  auto client = std::make_unique<KvCacheClient>(cfg, storageCfg, *fsClient_->mgmtd_client());
  ASSERT_OK(client->start(folly::getGlobalCPUExecutor()));

  KvBlobKey key("zero-len-probe", "zero-len-probe", 0);
  KvBlobUpdate update(key, net::RDMABuf{}, 0);
  auto wr = folly::coro::blockingWait(client->write(kTestTable, {&update, 1}));
  ASSERT_OK(wr[0]);

  // 1) Empty buffer: probe skipped.
  KvBlobReadReq readReq(key, net::RDMABuf{});
  auto rd = folly::coro::blockingWait(client->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(rd.size(), 1u);
  ASSERT_OK(rd[0]);
  ASSERT_TRUE(rd[0]->has_value());
  ASSERT_EQ((*rd[0])->dataLength, 0u);

  // 2) Real buffer: probeLen = min(4KB, 64KB) > 0, so the speculative DataChunk read is actually
  // issued against the missing DataChunk.
  std::vector<uint8_t> readBufData(64 * 1024, 0xAB);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq bufReadReq(key, readBuf);
  auto rdBuf = folly::coro::blockingWait(client->read(kTestTable, {&bufReadReq, 1}, false));
  ASSERT_EQ(rdBuf.size(), 1u);
  ASSERT_OK(rdBuf[0]) << "probe hitting the missing DataChunk must not be reported as corruption";
  ASSERT_TRUE(rdBuf[0]->has_value());
  ASSERT_EQ((*rdBuf[0])->dataLength, 0u);

  client->stop();
}

// direct_write_ec_threshold == 0 must not route a zero-length write into writeEC (which rejects it).
TEST_F(KvCacheClientTest, ZeroLengthWriteWithEcThresholdZero) {
  KvCacheClientConfig cfg;
  KvTableConfig tc;
  tc.set_chains_per_tree(4);
  tc.set_cr_chain_table_id(crTableId_);
  tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);
  tc.set_direct_write_ec_threshold(0_KB);
  setTableConfig(cfg, kTestTable, tc);
  auto storageCfg = createStorageConfig();
  auto client = std::make_unique<KvCacheClient>(cfg, storageCfg, *fsClient_->mgmtd_client());
  ASSERT_OK(client->start(folly::getGlobalCPUExecutor()));

  KvBlobKey key("zero-len-thresh0", "zero-len-thresh0", 0);
  KvBlobUpdate update(key, net::RDMABuf{}, 0);
  auto wr = folly::coro::blockingWait(client->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]) << "zero-length write must go to CR even when direct_write_ec_threshold == 0";
  ASSERT_EQ(wr[0]->meta.storageType, StorageType::CR);
  ASSERT_EQ(wr[0]->meta.length, 0u);

  KvBlobReadReq readReq(key, net::RDMABuf{});
  auto rd = folly::coro::blockingWait(client->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(rd.size(), 1u);
  ASSERT_OK(rd[0]);
  ASSERT_TRUE(rd[0]->has_value());
  ASSERT_EQ((*rd[0])->dataLength, 0u);

  client->stop();
}

// Write a large blob (EC path), then read it back and verify data.
TEST_F(KvCacheClientTest, WriteECThenRead) {
  std::vector<uint8_t> data;
  auto ecSize = randomECSize();
  generateRandomData(data, ecSize);

  // Buffer must hold data + parity: fragmentLen * (k+m)
  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  // Write
  KvBlobUpdate update(KvBlobKey("test-ec-blob", "test-ec-blob", 0), rdmaBuf, data.size());

  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // Verify write response
  auto &writeRsp = *writeResults[0];
  ASSERT_EQ(writeRsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(writeRsp.meta.length, data.size());
  ASSERT_FALSE(writeRsp.meta.etag.empty());
  ASSERT_FALSE(writeRsp.overwrittenMeta.has_value()) << "fresh write should not have overwrittenMeta";

  // Read — need a buffer for EC data
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());

  KvBlobReadReq readReq(KvBlobKey("test-ec-blob", "test-ec-blob", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);
}

// Write then metaOnly read — verify meta is returned but no data.
TEST_F(KvCacheClientTest, MetaOnlyRead) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());

  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("test-meta-only", "test-meta-only", 0), rdmaBuf, data.size());

  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // MetaOnly read — no data buffer needed
  KvBlobReadReq readReq;
  readReq.key = KvBlobKey("test-meta-only", "test-meta-only", 0);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, true));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, 0u);
  ASSERT_EQ(rsp.meta.length, data.size());
}

// Read a non-existent blob — should return std::nullopt (blob not found).
TEST_F(KvCacheClientTest, ReadNotFound) {
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("non-existent-blob", "non-existent-blob", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

// Write CR, then overwrite with EC, then read.
TEST_F(KvCacheClientTest, OverwriteCRWithEC) {
  // Create a client with short overwrite_existing_after so we can overwrite after a brief sleep
  KvCacheClientConfig owConfig;
  owConfig.set_overwrite_existing_after(1_s);
  KvTableConfig owTableConfig;
  owTableConfig.set_chains_per_tree(4);
  owTableConfig.set_cr_chain_table_id(crTableId_);
  owTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(owTableConfig, ecTableId_, ecData_, ecParity_);
  owTableConfig.set_overwrite_existing_after(std::optional<Duration>(1_s));
  setTableConfig(owConfig, kTestTable, owTableConfig);
  auto owStorageConfig = createStorageConfig();
  auto owClient = std::make_unique<KvCacheClient>(owConfig, owStorageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(owClient->start(folly::getGlobalCPUExecutor()));

  // First write a small blob (CR)
  std::vector<uint8_t> smallData;
  generateRandomData(smallData, randomCRSize());

  std::vector<uint8_t> smallBufData(64 * 1024, 0);
  memcpy(smallBufData.data(), smallData.data(), smallData.size());
  auto smallBuf = net::RDMABuf::createFromUserBuffer(smallBufData.data(), smallBufData.size());

  KvBlobUpdate update1(KvBlobKey("test-overwrite", "test-overwrite", 0), smallBuf, smallData.size());

  // No fault injection — overwrite tests verify overwrittenMeta which requires the initial
  // readCR inside writeImpl to succeed deterministically.
  auto wr1 = folly::coro::blockingWait(owClient->write(kTestTable, {&update1, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  // First write should have no overwrite
  auto &wr1Rsp = *wr1[0];
  ASSERT_EQ(wr1Rsp.meta.storageType, StorageType::CR);
  ASSERT_FALSE(wr1Rsp.overwrittenMeta.has_value());

  // Sleep to exceed overwrite_existing_after threshold
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Now overwrite with a large blob (EC)
  std::vector<uint8_t> largeData;
  generateRandomData(largeData, randomECSize());

  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(largeData.size(), k, m);

  std::vector<uint8_t> largeBufData(totalBufSize, 0);
  memcpy(largeBufData.data(), largeData.data(), largeData.size());
  auto largeBuf = net::RDMABuf::createFromUserBuffer(largeBufData.data(), largeBufData.size());

  KvBlobUpdate update2(KvBlobKey("test-overwrite", "test-overwrite", 0), largeBuf, largeData.size());

  auto wr2 = folly::coro::blockingWait(owClient->write(kTestTable, {&update2, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  // Second write should report overwrite of the CR blob
  auto &wr2Rsp = *wr2[0];
  ASSERT_EQ(wr2Rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(wr2Rsp.meta.length, largeData.size());
  ASSERT_TRUE(wr2Rsp.overwrittenMeta.has_value()) << "overwrite should report old meta";
  ASSERT_EQ(wr2Rsp.overwrittenMeta->storageType, StorageType::CR);
  ASSERT_EQ(wr2Rsp.overwrittenMeta->length, smallData.size());
  ASSERT_EQ(wr2Rsp.overwrittenMeta->etag, wr1Rsp.meta.etag);

  // Read back and verify
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());

  KvBlobReadReq readReq(KvBlobKey("test-overwrite", "test-overwrite", 0), readBuf);

  auto readResults = folly::coro::blockingWait(owClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, largeData.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), largeData.data(), largeData.size()), 0);

  owClient->stop();
}

// random_mode_select (testing only): on a SINGLE key, repeatedly write / overwrite / remove /
// re-write with EC-sized data. Each write independently flips between implicit and per-blob mode
// at 50%, so the same key bounces between the two group sources across operations. Verifies that
// every read returns the exact bytes last written AND a mode (ec_groups empty vs not) matching that
// write's response — i.e. cross-mode transitions never corrupt data — and that both modes occur.
TEST_F(KvCacheClientTest, RandomModeSelectFlipFlopSingleKey) {
  // Dedicated client: per-blob allocator with random_mode_select, and zero overwrite thresholds so
  // a tight write/overwrite/remove loop never gets rejected as "too recent".
  KvCacheClientConfig cfg;
  KvTableConfig tc;
  tc.set_chains_per_tree(4);
  tc.set_cr_chain_table_id(crTableId_);
  tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);  // random_mode_select=true by default
  tc.set_overwrite_existing_after(std::optional<Duration>(0_s));
  tc.set_overwrite_in_progress_after(std::optional<Duration>(0_s));
  setTableConfig(cfg, kTestTable, tc);
  auto storageCfg = createStorageConfig();
  auto client = std::make_unique<KvCacheClient>(cfg, storageCfg, *fsClient_->mgmtd_client());
  ASSERT_OK(client->start(folly::getGlobalCPUExecutor()));

  const std::string keyStr = "rand-mode-flip";
  KvBlobKey key(keyStr, keyStr, 0);
  const auto k = ecData_;
  const auto m = ecParity_;

  bool exists = false;
  bool perBlobSeen = false;
  bool implicitSeen = false;
  bool lastPerBlob = false;
  std::vector<uint8_t> expected;

  // Write fresh EC-sized data; record whether this write landed per-blob (ec_groups non-empty).
  auto writeOnce = [&]() {
    generateRandomData(expected, randomECSize());
    std::vector<uint8_t> buf(ecBufSize(expected.size(), k, m), 0);
    memcpy(buf.data(), expected.data(), expected.size());
    auto rbuf = net::RDMABuf::createFromUserBuffer(buf.data(), buf.size());
    KvBlobUpdate upd(key, rbuf, expected.size());
    auto wr = folly::coro::blockingWait(client->write(kTestTable, {&upd, 1}));
    ASSERT_EQ(wr.size(), 1u);
    ASSERT_OK(wr[0]);
    ASSERT_EQ(wr[0]->meta.storageType, StorageType::EC);
    lastPerBlob = !wr[0]->meta.ec_groups.empty();
    if (lastPerBlob) {
      perBlobSeen = true;
    } else {
      implicitSeen = true;
    }
    exists = true;
  };

  // Read back and assert bytes + mode match what the last write produced.
  auto readAndVerify = [&](bool expectPerBlob) {
    std::vector<uint8_t> rbufData(ecBufSize(expected.size(), k, m), 0);
    auto rbuf = net::RDMABuf::createFromUserBuffer(rbufData.data(), rbufData.size());
    KvBlobReadReq req(key, rbuf);
    auto rr = folly::coro::blockingWait(client->read(kTestTable, {&req, 1}, false));
    ASSERT_EQ(rr.size(), 1u);
    ASSERT_OK(rr[0]);
    ASSERT_TRUE(rr[0]->has_value()) << "blob should exist after write";
    auto &rsp = **rr[0];
    ASSERT_EQ(rsp.dataLength, expected.size());
    ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
    EXPECT_EQ(!rsp.meta.ec_groups.empty(), expectPerBlob) << "read mode must match the write's mode";
    ASSERT_EQ(memcmp(rbufData.data(), expected.data(), expected.size()), 0) << "data corrupted across mode switch";
  };

  auto assertGone = [&]() {
    std::vector<uint8_t> rbufData(64 * 1024, 0);
    auto rbuf = net::RDMABuf::createFromUserBuffer(rbufData.data(), rbufData.size());
    KvBlobReadReq req(key, rbuf);
    auto rr = folly::coro::blockingWait(client->read(kTestTable, {&req, 1}, false));
    ASSERT_EQ(rr.size(), 1u);
    ASSERT_OK(rr[0]);
    ASSERT_FALSE(rr[0]->has_value()) << "removed blob must be gone";
  };

  // Establish the blob, then run a randomized write/overwrite/remove sequence on the same key.
  writeOnce();
  readAndVerify(lastPerBlob);

  constexpr int kIters = 40;
  for (int i = 0; i < kIters; ++i) {
    if (exists && folly::Random::oneIn(3)) {
      KvBlobKey rk(keyStr, keyStr, 0);
      auto rm = folly::coro::blockingWait(client->remove(kTestTable, {&rk, 1}));
      ASSERT_EQ(rm.size(), 1u);
      ASSERT_OK(rm[0]);
      exists = false;
      assertGone();
    }
    writeOnce();  // fresh write after remove, or in-place overwrite — mode re-rolled either way
    readAndVerify(lastPerBlob);
  }

  // 41 writes at 50% each: both modes are virtually certain to appear, proving the toggle works.
  EXPECT_TRUE(perBlobSeen) << "random_mode_select should produce per-blob writes";
  EXPECT_TRUE(implicitSeen) << "random_mode_select should produce implicit writes";

  client->stop();
}

// ============================================================================
// Remove tests
// ============================================================================

TEST_F(KvCacheClientTest, RemoveForceCR) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());

  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-force-cr", "rm-force-cr", 0), rdmaBuf, data.size());
  // No fault injection — remove tests verify removedMeta which requires the initial
  // readCR inside removeForceImpl to succeed deterministically.
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Force remove by key
  KvBlobKey removeKey("rm-force-cr", "rm-force-cr", 0);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Verify remove response
  auto &rmRsp = *rmResults[0];
  ASSERT_TRUE(rmRsp.removedMeta.has_value()) << "should report removed blob meta";
  ASSERT_EQ(rmRsp.removedMeta->storageType, StorageType::CR);
  ASSERT_EQ(rmRsp.removedMeta->length, data.size());
  ASSERT_FALSE(rmRsp.gcInfo.has_value()) << "CR remove should not have gcInfo";

  // Read should return not found
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-force-cr", "rm-force-cr", 0), readBuf);

  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

TEST_F(KvCacheClientTest, RemoveForceEC) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());

  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-force-ec", "rm-force-ec", 0), rdmaBuf, data.size());
  // No fault injection — remove tests verify removedMeta.
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Force remove by key
  KvBlobKey removeKey("rm-force-ec", "rm-force-ec", 0);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Verify remove response
  auto &rmRsp = *rmResults[0];
  ASSERT_TRUE(rmRsp.removedMeta.has_value()) << "should report removed blob meta";
  ASSERT_EQ(rmRsp.removedMeta->storageType, StorageType::EC);
  ASSERT_EQ(rmRsp.removedMeta->length, data.size());
  ASSERT_TRUE(rmRsp.gcInfo.has_value()) << "EC remove should have gcInfo";
  if (rmRsp.removedMeta->ec_groups.empty()) {
    ASSERT_EQ(rmRsp.gcInfo->implicitEtag, rmRsp.removedMeta->etag);
    ASSERT_TRUE(rmRsp.gcInfo->implicitCleanable());
  } else {
    ASSERT_TRUE(rmRsp.gcInfo->implicitEtag.empty());
    ASSERT_FALSE(rmRsp.gcInfo->implicitCleanable());
    ASSERT_FALSE(rmRsp.gcInfo->removingGroups.empty());
  }

  // Read should return not found
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-force-ec", "rm-force-ec", 0), readBuf);

  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

TEST_F(KvCacheClientTest, RemoveForceNonExistent) {
  KvBlobKey removeKey("non-existent-remove", "non-existent-remove", 0);
  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Non-existent blob: both fields should be nullopt
  auto &rmRsp = *rmResults[0];
  ASSERT_FALSE(rmRsp.removedMeta.has_value()) << "non-existent blob should not have removedMeta";
  ASSERT_FALSE(rmRsp.gcInfo.has_value()) << "non-existent blob should not have gcInfo";
}

TEST_F(KvCacheClientTest, RemoveConditionalCR) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());

  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-cond-cr", "rm-cond-cr", 0), rdmaBuf, data.size());
  // No fault injection — conditional remove tests verify removedMeta.
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Read metadata to get current etag
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("rm-cond-cr", "rm-cond-cr", 0);
  auto metaResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(metaResults.size(), 1u);
  ASSERT_OK(metaResults[0]);
  ASSERT_TRUE(metaResults[0]->has_value());
  auto &meta = (**metaResults[0]).meta;

  // Conditional remove with matching metadata
  KvBlobInfo target;
  target.key = KvBlobKey("rm-cond-cr", "rm-cond-cr", 0);
  target.meta = meta;
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&target, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Verify remove response
  auto &rmRsp = *rmResults[0];
  ASSERT_TRUE(rmRsp.removedMeta.has_value()) << "should report removed blob meta";
  ASSERT_EQ(rmRsp.removedMeta->storageType, StorageType::CR);
  ASSERT_EQ(rmRsp.removedMeta->length, data.size());
  ASSERT_FALSE(rmRsp.gcInfo.has_value()) << "CR conditional remove should not have gcInfo";

  // Read should return not found
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-cond-cr", "rm-cond-cr", 0), readBuf);

  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

TEST_F(KvCacheClientTest, RemoveConditionalEC) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());

  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-cond-ec", "rm-cond-ec", 0), rdmaBuf, data.size());
  // No fault injection — conditional remove tests verify removedMeta.
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Read metadata
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("rm-cond-ec", "rm-cond-ec", 0);
  auto metaResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(metaResults.size(), 1u);
  ASSERT_OK(metaResults[0]);
  ASSERT_TRUE(metaResults[0]->has_value());
  auto &meta = (**metaResults[0]).meta;

  // Conditional remove
  KvBlobInfo target;
  target.key = KvBlobKey("rm-cond-ec", "rm-cond-ec", 0);
  target.meta = meta;
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&target, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Verify remove response
  auto &rmRsp = *rmResults[0];
  ASSERT_TRUE(rmRsp.removedMeta.has_value()) << "should report removed blob meta";
  ASSERT_EQ(rmRsp.removedMeta->storageType, StorageType::EC);
  ASSERT_EQ(rmRsp.removedMeta->length, data.size());
  ASSERT_TRUE(rmRsp.gcInfo.has_value()) << "EC conditional remove should have gcInfo";
  if (meta.ec_groups.empty()) {
    ASSERT_EQ(rmRsp.gcInfo->implicitEtag, rmRsp.removedMeta->etag);
    ASSERT_TRUE(rmRsp.gcInfo->implicitCleanable());
  } else {
    ASSERT_TRUE(rmRsp.gcInfo->implicitEtag.empty());
    ASSERT_FALSE(rmRsp.gcInfo->implicitCleanable());
    ASSERT_FALSE(rmRsp.gcInfo->removingGroups.empty());
  }

  // Read should return not found
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-cond-ec", "rm-cond-ec", 0), readBuf);

  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

// Conditional remove on an EC blob that has a coexisting GcChunk (e.g. EC→CR overwrite
// residual, or migration-in-progress). removeCond uses FailIfExists for its GcChunk, so
// the existing GcChunk causes a conflict. The call must return kTxnPermanentError rather
// than a retryable error — otherwise the transaction framework would retry indefinitely.
TEST_F(KvCacheClientTest, RemoveConditionalECWithGcChunk) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());

  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-cond-gc", "rm-cond-gc", 0), rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Read metadata for conditional remove.
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("rm-cond-gc", "rm-cond-gc", 0);
  auto metaResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(metaResults.size(), 1u);
  ASSERT_OK(metaResults[0]);
  ASSERT_TRUE(metaResults[0]->has_value());
  auto &meta = (**metaResults[0]).meta;

  // Inject a GcChunk alongside the live blob (started=true ⇒ cleanable, no active writer
  // suspect; deleteMetaChunk=false ⇒ Meta stays). This simulates a residual from a prior
  // EC→CR overwrite or a migration whose best-effort cleanup hasn't completed yet.
  auto injectResult =
      folly::coro::blockingWait(kvClient_->injectGcChunkForTest(kTestTable,
                                                                KvBlobKey("rm-cond-gc", "rm-cond-gc", 0),
                                                                /*started=*/true,
                                                                /*deleteMetaChunk=*/false));
  ASSERT_OK(injectResult);

  // Verify: both Meta and GcChunk coexist.
  auto inspectResult =
      folly::coro::blockingWait(kvClient_->inspect(kTestTable, KvBlobKey("rm-cond-gc", "rm-cond-gc", 0)));
  ASSERT_OK(inspectResult);
  ASSERT_TRUE(inspectResult->meta.has_value()) << "MetaChunk should still exist";
  ASSERT_TRUE(inspectResult->gcInfo.has_value()) << "GcChunk should coexist with Meta";

  // Conditional remove must return a definitive error, not kAbortedByBatch (which would
  // cause infinite transaction retries).
  KvBlobInfo target;
  target.key = KvBlobKey("rm-cond-gc", "rm-cond-gc", 0);
  target.meta = meta;
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&target, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_FALSE(rmResults[0].hasValue()) << "removeCond should fail when GcChunk coexists";
  ASSERT_TRUE(rmResults[0].error().code() == StorageClientCode::kTxnPermanentError ||
              rmResults[0].error().code() == StorageClientCode::kChunkAlreadyExists)
      << "Expected kTxnPermanentError or kChunkAlreadyExists, got: " << rmResults[0].error().describe();

  // Blob should still exist — conditional delete must not delete Meta when GcChunk conflicts.
  KvBlobReadReq readReq(KvBlobKey("rm-cond-gc", "rm-cond-gc", 0), net::RDMABuf{});
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, true));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value()) << "blob should still exist after failed removeCond";
}

TEST_F(KvCacheClientTest, RemoveConditionalStaleMeta) {
  // Create a client with short overwrite_existing_after so we can overwrite after a brief sleep
  KvCacheClientConfig owConfig;
  owConfig.set_overwrite_existing_after(1_s);
  KvTableConfig owTableConfig;
  owTableConfig.set_chains_per_tree(4);
  owTableConfig.set_cr_chain_table_id(crTableId_);
  owTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(owTableConfig, ecTableId_, ecData_, ecParity_);
  owTableConfig.set_overwrite_existing_after(std::optional<Duration>(1_s));
  setTableConfig(owConfig, kTestTable, owTableConfig);
  auto owStorageConfig = createStorageConfig();
  auto owClient = std::make_unique<KvCacheClient>(owConfig, owStorageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(owClient->start(folly::getGlobalCPUExecutor()));

  std::vector<uint8_t> data1;
  generateRandomData(data1, randomCRSize());

  std::vector<uint8_t> bufData1(64 * 1024, 0);
  memcpy(bufData1.data(), data1.data(), data1.size());
  auto rdmaBuf1 = net::RDMABuf::createFromUserBuffer(bufData1.data(), bufData1.size());

  KvBlobUpdate update1(KvBlobKey("rm-stale", "rm-stale", 0), rdmaBuf1, data1.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr1 = folly::coro::blockingWait(owClient->write(kTestTable, {&update1, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  // Read current meta
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("rm-stale", "rm-stale", 0);
  FAULT_INJECTION_SET(5, 2);
  auto metaResults = folly::coro::blockingWait(owClient->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(metaResults.size(), 1u);
  ASSERT_OK(metaResults[0]);
  auto staleMeta = (**metaResults[0]).meta;

  // Sleep to exceed overwrite_existing_after threshold
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Overwrite the blob so the etag changes
  std::vector<uint8_t> data2;
  generateRandomData(data2, randomCRSize());

  std::vector<uint8_t> bufData2(64 * 1024, 0);
  memcpy(bufData2.data(), data2.data(), data2.size());
  auto rdmaBuf2 = net::RDMABuf::createFromUserBuffer(bufData2.data(), bufData2.size());

  KvBlobUpdate update2(KvBlobKey("rm-stale", "rm-stale", 0), rdmaBuf2, data2.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr2 = folly::coro::blockingWait(owClient->write(kTestTable, {&update2, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  // Conditional remove with the stale (old) meta — should fail with version mismatch
  KvBlobInfo target;
  target.key = KvBlobKey("rm-stale", "rm-stale", 0);
  target.meta = staleMeta;
  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(owClient->remove(kTestTable, {&target, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_FALSE(rmResults[0].hasValue());

  // Blob should still be readable with the new data
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-stale", "rm-stale", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(owClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value());
  ASSERT_EQ((**readResults[0]).dataLength, data2.size());

  owClient->stop();
}

TEST_F(KvCacheClientTest, RemoveConditionalFailsAfterReadUpdatesAccessTimestamp) {
  // Write a CR blob
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-ts", "rm-ts", 0), rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Read with skipUpdateAccessTs=true to get baseline meta without changing access timestamp.
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("rm-ts", "rm-ts", 0);
  auto baselineResults = folly::coro::blockingWait(
      kvClient_->read(kTestTable, {&metaReq, 1}, true, std::nullopt, /*skipUpdateAccessTs=*/true));
  ASSERT_EQ(baselineResults.size(), 1u);
  ASSERT_OK(baselineResults[0]);
  ASSERT_TRUE(baselineResults[0]->has_value());
  auto staleMeta = (**baselineResults[0]).meta;

  // Sleep 1s so the next read gets a strictly newer timestamp (second granularity).
  std::this_thread::sleep_for(std::chrono::seconds(1));

  // Full read to update access timestamp on the server.
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-ts", "rm-ts", 0), readBuf);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value());

  // Sanity: the full read should have advanced primaryTs beyond the baseline.
  ASSERT_GT((**readResults[0]).meta.accessTimestamp.primaryTs(), staleMeta.accessTimestamp.primaryTs());

  // removeCond with the old meta — should fail because access timestamp has been updated.
  KvBlobInfo target;
  target.key = KvBlobKey("rm-ts", "rm-ts", 0);
  target.meta = staleMeta;
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&target, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_FALSE(rmResults[0].hasValue()) << "removeCond should fail when access timestamp has advanced";

  // Blob should still be readable.
  auto verifyResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(verifyResults.size(), 1u);
  ASSERT_OK(verifyResults[0]);
  ASSERT_TRUE(verifyResults[0]->has_value()) << "blob should still exist after failed removeCond";
  ASSERT_EQ((**verifyResults[0]).dataLength, data.size());
}

TEST_F(KvCacheClientTest, RemoveForceRejectsRecentlyAccessedBlob) {
  // Create a client with force_remove_min_access_age = 60s.
  // Any blob accessed within the last 60 seconds should be protected from force removal.
  KvCacheClientConfig protConfig;
  protConfig.set_force_remove_min_access_age(60_s);
  KvTableConfig protTableConfig;
  protTableConfig.set_chains_per_tree(4);
  protTableConfig.set_cr_chain_table_id(crTableId_);
  protTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(protTableConfig, ecTableId_, ecData_, ecParity_);
  protTableConfig.set_name(kTestTable);
  setTableConfig(protConfig, kTestTable, protTableConfig);
  auto protStorageConfig = createStorageConfig();
  auto protClient = std::make_unique<KvCacheClient>(protConfig, protStorageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(protClient->start(folly::getGlobalCPUExecutor()));

  // Write a CR blob.
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-force-prot", "rm-force-prot", 0), rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(protClient->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Do a full read to set access timestamp.
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-force-prot", "rm-force-prot", 0), readBuf);
  auto readResults = folly::coro::blockingWait(protClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value());

  // Force remove should be rejected because the blob was accessed within 60s.
  KvBlobKey removeKey("rm-force-prot", "rm-force-prot", 0);
  auto rmResults = folly::coro::blockingWait(protClient->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_FALSE(rmResults[0].hasValue()) << "force remove should be rejected for recently accessed blob";

  // Blob should still be readable.
  auto verifyResults = folly::coro::blockingWait(protClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(verifyResults.size(), 1u);
  ASSERT_OK(verifyResults[0]);
  ASSERT_TRUE(verifyResults[0]->has_value()) << "blob should still exist after rejected force remove";
  ASSERT_EQ((**verifyResults[0]).dataLength, data.size());

  protClient->stop();
}

TEST_F(KvCacheClientTest, RemoveForceSucceedsWithZeroMinAccessAge) {
  // Default config: force_remove_min_access_age = 0 (disabled).
  // Force remove should succeed regardless of access time.
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-force-nocheck", "rm-force-nocheck", 0), rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Full read to update access timestamp.
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-force-nocheck", "rm-force-nocheck", 0), readBuf);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  // Force remove should still succeed (default config, no protection).
  KvBlobKey removeKey("rm-force-nocheck", "rm-force-nocheck", 0);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);
  ASSERT_TRUE(rmResults[0]->removedMeta.has_value());

  // Read should return not found.
  auto verifyResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(verifyResults.size(), 1u);
  ASSERT_OK(verifyResults[0]);
  ASSERT_FALSE(verifyResults[0]->has_value());
}

TEST_F(KvCacheClientTest, RemoveForceAccessProtectionPerTableOverride) {
  // Global config: no protection. Per-table override: 60s protection.
  KvCacheClientConfig cfg;
  cfg.set_force_remove_min_access_age(Duration::zero());
  KvTableConfig tc;
  tc.set_chains_per_tree(4);
  tc.set_cr_chain_table_id(crTableId_);
  tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);
  tc.set_name(kTestTable);
  tc.set_force_remove_min_access_age(std::optional<Duration>(60_s));
  setTableConfig(cfg, kTestTable, tc);
  auto sc = createStorageConfig();
  auto client = std::make_unique<KvCacheClient>(cfg, sc, *fsClient_->mgmtd_client());
  ASSERT_OK(client->start(folly::getGlobalCPUExecutor()));

  // Write and read a blob.
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("rm-force-pertbl", "rm-force-pertbl", 0), rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(client->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-force-pertbl", "rm-force-pertbl", 0), readBuf);
  auto readResults = folly::coro::blockingWait(client->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  // Force remove should be rejected (per-table 60s protection).
  KvBlobKey removeKey("rm-force-pertbl", "rm-force-pertbl", 0);
  auto rmResults = folly::coro::blockingWait(client->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_FALSE(rmResults[0].hasValue()) << "per-table override should protect recently accessed blob";

  client->stop();
}

TEST_F(KvCacheClientTest, BatchWriteThenBatchRead) {
  const int batchSize = 4;
  std::vector<std::vector<uint8_t>> datas(batchSize);
  std::vector<std::vector<uint8_t>> bufs(batchSize);
  std::vector<net::RDMABuf> rdmaBufs;
  std::vector<KvBlobUpdate> updates;

  for (int i = 0; i < batchSize; i++) {
    generateRandomData(datas[i], randomCRSize());
    bufs[i].resize(64 * 1024, 0);
    memcpy(bufs[i].data(), datas[i].data(), datas[i].size());
    rdmaBufs.push_back(net::RDMABuf::createFromUserBuffer(bufs[i].data(), bufs[i].size()));

    auto key = fmt::format("batch-{}", i);
    updates.emplace_back(KvBlobKey(key, key, 0), rdmaBufs[i], datas[i].size());
  }

  // Batch write
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {updates.data(), updates.size()}));
  ASSERT_EQ(writeResults.size(), (size_t)batchSize);
  for (int i = 0; i < batchSize; i++) {
    ASSERT_OK(writeResults[i]);
  }

  // Batch read
  std::vector<std::vector<uint8_t>> readBufs(batchSize);
  std::vector<net::RDMABuf> readRdmaBufs;
  std::vector<KvBlobReadReq> readReqs;

  for (int i = 0; i < batchSize; i++) {
    readBufs[i].resize(64 * 1024, 0);
    readRdmaBufs.push_back(net::RDMABuf::createFromUserBuffer(readBufs[i].data(), readBufs[i].size()));

    auto key = fmt::format("batch-{}", i);
    readReqs.emplace_back(KvBlobKey(key, key, 0), readRdmaBufs[i]);
  }

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {readReqs.data(), readReqs.size()}, false));
  ASSERT_EQ(readResults.size(), (size_t)batchSize);
  for (int i = 0; i < batchSize; i++) {
    ASSERT_OK(readResults[i]);
    ASSERT_TRUE(readResults[i]->has_value());
    auto &rsp = **readResults[i];
    ASSERT_EQ(rsp.dataLength, datas[i].size());
    ASSERT_EQ(memcmp(readBufs[i].data(), datas[i].data(), datas[i].size()), 0);
  }
}

TEST_F(KvCacheClientTest, BatchRemove) {
  const int batchSize = 3;

  // Write blobs
  for (int i = 0; i < batchSize; i++) {
    std::vector<uint8_t> data;
    generateRandomData(data, randomCRSize());

    std::vector<uint8_t> bufData(64 * 1024, 0);
    memcpy(bufData.data(), data.data(), data.size());
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

    auto key = fmt::format("batch-rm-{}", i);
    KvBlobUpdate update(KvBlobKey(key, key, 0), rdmaBuf, data.size());
    FAULT_INJECTION_SET(5, 2);
    auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    ASSERT_EQ(wr.size(), 1u);
    ASSERT_OK(wr[0]);
  }

  // Batch remove
  std::vector<KvBlobKey> removeKeys;
  for (int i = 0; i < batchSize; i++) {
    auto key = fmt::format("batch-rm-{}", i);
    removeKeys.emplace_back(key, key, 0);
  }

  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {removeKeys.data(), removeKeys.size()}));
  ASSERT_EQ(rmResults.size(), (size_t)batchSize);
  for (int i = 0; i < batchSize; i++) {
    ASSERT_OK(rmResults[i]);
  }

  // Verify all are gone
  for (int i = 0; i < batchSize; i++) {
    std::vector<uint8_t> readBufData(64 * 1024, 0);
    auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
    auto key = fmt::format("batch-rm-{}", i);
    KvBlobReadReq readReq(KvBlobKey(key, key, 0), readBuf);

    FAULT_INJECTION_SET(5, 2);
    auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
    ASSERT_EQ(readResults.size(), 1u);
    ASSERT_OK(readResults[0]);
    ASSERT_FALSE(readResults[0]->has_value()) << "Blob batch-rm-" << i << " should have been removed";
  }
}

// MetaOnly batch read with mixed existing/non-existing keys interleaved.
// Verifies checkFastPath correctly maps responses to requests by index.
TEST_F(KvCacheClientTest, CheckMixedBatch) {
  const int numExisting = 3;
  const int numNonExisting = 2;
  const int batchSize = numExisting + numNonExisting;

  // Write some blobs
  std::vector<std::string> existingKeys;
  for (int i = 0; i < numExisting; i++) {
    std::vector<uint8_t> data;
    generateRandomData(data, randomCRSize());

    std::vector<uint8_t> bufData(64 * 1024, 0);
    memcpy(bufData.data(), data.data(), data.size());
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

    auto key = fmt::format("check-mixed-{}", i);
    existingKeys.push_back(key);
    KvBlobUpdate update(KvBlobKey(key, key, 0), rdmaBuf, data.size());

    FAULT_INJECTION_SET(5, 2);
    auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    ASSERT_EQ(wr.size(), 1u);
    ASSERT_OK(wr[0]);
  }

  // Build a mixed batch: interleave existing and non-existing keys
  // Order: existing, non-existing, existing, non-existing, existing
  std::vector<KvBlobReadReq> readReqs(batchSize);
  std::vector<bool> expectedFound(batchSize);

  readReqs[0].key = KvBlobKey(existingKeys[0], existingKeys[0], 0);
  expectedFound[0] = true;
  readReqs[1].key = KvBlobKey("check-nonexist-1", "check-nonexist-1", 0);
  expectedFound[1] = false;
  readReqs[2].key = KvBlobKey(existingKeys[1], existingKeys[1], 0);
  expectedFound[2] = true;
  readReqs[3].key = KvBlobKey("check-nonexist-2", "check-nonexist-2", 0);
  expectedFound[3] = false;
  readReqs[4].key = KvBlobKey(existingKeys[2], existingKeys[2], 0);
  expectedFound[4] = true;

  // MetaOnly read → triggers checkFastPath
  FAULT_INJECTION_SET(5, 2);
  auto results = folly::coro::blockingWait(kvClient_->read(kTestTable, {readReqs.data(), readReqs.size()}, true));

  ASSERT_EQ(results.size(), (size_t)batchSize);

  for (int i = 0; i < batchSize; i++) {
    ASSERT_OK(results[i]) << "Request " << i << " should not have transport error";
    if (expectedFound[i]) {
      ASSERT_TRUE(results[i]->has_value()) << "Request " << i << " should find the blob";
      EXPECT_EQ((*results[i])->dataLength, 0u) << "MetaOnly read should return no data";
    } else {
      ASSERT_FALSE(results[i]->has_value()) << "Request " << i << " should not find the blob";
    }
  }
}

// ============================================================================
// Overwrite direction tests
// ============================================================================

TEST_F(KvCacheClientTest, OverwriteECWithCR) {
  // Create a client with short overwrite_existing_after so we can overwrite after a brief sleep
  KvCacheClientConfig owConfig;
  owConfig.set_overwrite_existing_after(1_s);
  KvTableConfig owTableConfig;
  owTableConfig.set_chains_per_tree(4);
  owTableConfig.set_cr_chain_table_id(crTableId_);
  owTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(owTableConfig, ecTableId_, ecData_, ecParity_);
  owTableConfig.set_overwrite_existing_after(std::optional<Duration>(1_s));
  setTableConfig(owConfig, kTestTable, owTableConfig);
  auto owStorageConfig = createStorageConfig();
  auto owClient = std::make_unique<KvCacheClient>(owConfig, owStorageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(owClient->start(folly::getGlobalCPUExecutor()));

  auto k = ecData_;
  auto m = ecParity_;

  // Write large blob (EC)
  std::vector<uint8_t> largeData;
  generateRandomData(largeData, randomECSize());
  auto totalBufSize = ecBufSize(largeData.size(), k, m);

  std::vector<uint8_t> largeBuf(totalBufSize, 0);
  memcpy(largeBuf.data(), largeData.data(), largeData.size());
  auto largeRdma = net::RDMABuf::createFromUserBuffer(largeBuf.data(), largeBuf.size());

  KvBlobUpdate update1(KvBlobKey("ec-to-cr", "ec-to-cr", 0), largeRdma, largeData.size());
  // No fault injection — overwrite tests verify overwrittenMeta which requires the initial
  // readCR inside writeImpl to succeed deterministically.
  auto wr1 = folly::coro::blockingWait(owClient->write(kTestTable, {&update1, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  auto &wr1Rsp = *wr1[0];
  ASSERT_EQ(wr1Rsp.meta.storageType, StorageType::EC);
  ASSERT_FALSE(wr1Rsp.overwrittenMeta.has_value());

  // Sleep to exceed overwrite_existing_after threshold
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Overwrite with small blob (CR)
  std::vector<uint8_t> smallData;
  generateRandomData(smallData, randomCRSize());
  std::vector<uint8_t> smallBuf(64 * 1024, 0);
  memcpy(smallBuf.data(), smallData.data(), smallData.size());
  auto smallRdma = net::RDMABuf::createFromUserBuffer(smallBuf.data(), smallBuf.size());

  KvBlobUpdate update2(KvBlobKey("ec-to-cr", "ec-to-cr", 0), smallRdma, smallData.size());
  auto wr2 = folly::coro::blockingWait(owClient->write(kTestTable, {&update2, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  // Second write should report overwrite of the EC blob
  auto &wr2Rsp = *wr2[0];
  ASSERT_EQ(wr2Rsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(wr2Rsp.meta.length, smallData.size());
  ASSERT_TRUE(wr2Rsp.overwrittenMeta.has_value()) << "overwrite should report old meta";
  ASSERT_EQ(wr2Rsp.overwrittenMeta->storageType, StorageType::EC);
  ASSERT_EQ(wr2Rsp.overwrittenMeta->length, largeData.size());
  ASSERT_EQ(wr2Rsp.overwrittenMeta->etag, wr1Rsp.meta.etag);

  // Read back — should be CR with small data
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("ec-to-cr", "ec-to-cr", 0), readBuf);

  auto readResults = folly::coro::blockingWait(owClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, smallData.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(memcmp(readBufData.data(), smallData.data(), smallData.size()), 0);

  owClient->stop();
}

TEST_F(KvCacheClientTest, OverwriteECWithEC) {
  // Create a client with short overwrite_existing_after so we can overwrite after a brief sleep
  KvCacheClientConfig owConfig;
  owConfig.set_overwrite_existing_after(1_s);
  KvTableConfig owTableConfig;
  owTableConfig.set_chains_per_tree(4);
  owTableConfig.set_cr_chain_table_id(crTableId_);
  owTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(owTableConfig, ecTableId_, ecData_, ecParity_);
  owTableConfig.set_overwrite_existing_after(std::optional<Duration>(1_s));
  setTableConfig(owConfig, kTestTable, owTableConfig);
  auto owStorageConfig = createStorageConfig();
  auto owClient = std::make_unique<KvCacheClient>(owConfig, owStorageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(owClient->start(folly::getGlobalCPUExecutor()));

  auto k = ecData_;
  auto m = ecParity_;

  // Write first EC blob
  std::vector<uint8_t> data1;
  generateRandomData(data1, randomECSize());
  auto buf1Size = ecBufSize(data1.size(), k, m);

  std::vector<uint8_t> buf1(buf1Size, 0);
  memcpy(buf1.data(), data1.data(), data1.size());
  auto rdma1 = net::RDMABuf::createFromUserBuffer(buf1.data(), buf1.size());

  KvBlobUpdate update1(KvBlobKey("ec-to-ec", "ec-to-ec", 0), rdma1, data1.size());
  // No fault injection — overwrite tests verify overwrittenMeta which requires the initial
  // readCR inside writeImpl to succeed deterministically.
  auto wr1 = folly::coro::blockingWait(owClient->write(kTestTable, {&update1, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  auto &wr1Rsp = *wr1[0];
  ASSERT_EQ(wr1Rsp.meta.storageType, StorageType::EC);
  ASSERT_FALSE(wr1Rsp.overwrittenMeta.has_value());

  // Sleep to exceed overwrite_existing_after threshold
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Overwrite with different-sized EC blob
  std::vector<uint8_t> data2;
  generateRandomData(data2, randomECSize());
  auto buf2Size = ecBufSize(data2.size(), k, m);

  std::vector<uint8_t> buf2(buf2Size, 0);
  memcpy(buf2.data(), data2.data(), data2.size());
  auto rdma2 = net::RDMABuf::createFromUserBuffer(buf2.data(), buf2.size());

  KvBlobUpdate update2(KvBlobKey("ec-to-ec", "ec-to-ec", 0), rdma2, data2.size());
  auto wr2 = folly::coro::blockingWait(owClient->write(kTestTable, {&update2, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  // Second write should report overwrite of the first EC blob
  auto &wr2Rsp = *wr2[0];
  ASSERT_EQ(wr2Rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(wr2Rsp.meta.length, data2.size());
  ASSERT_TRUE(wr2Rsp.overwrittenMeta.has_value()) << "overwrite should report old meta";
  ASSERT_EQ(wr2Rsp.overwrittenMeta->storageType, StorageType::EC);
  ASSERT_EQ(wr2Rsp.overwrittenMeta->length, data1.size());
  ASSERT_EQ(wr2Rsp.overwrittenMeta->etag, wr1Rsp.meta.etag);

  // Read back
  std::vector<uint8_t> readBuf(buf2Size, 0);
  auto readRdma = net::RDMABuf::createFromUserBuffer(readBuf.data(), readBuf.size());
  KvBlobReadReq readReq(KvBlobKey("ec-to-ec", "ec-to-ec", 0), readRdma);

  auto readResults = folly::coro::blockingWait(owClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data2.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBuf.data(), data2.data(), data2.size()), 0);

  owClient->stop();
}

// ============================================================================
// Write with userAttrs / parentKey tests
// ============================================================================

TEST_F(KvCacheClientTest, WriteWithUserAttrs) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());

  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  TagsMap attrs(std::vector<TagsMap::value_type>{{"model", "example-v3"}, {"layer", "42"}});
  KvBlobUpdate update(KvBlobKey("attrs-blob", "attrs-blob", 0), rdmaBuf, data.size(), std::nullopt, attrs);
  FAULT_INJECTION_SET(5, 2);
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // MetaOnly read to check attributes
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("attrs-blob", "attrs-blob", 0);
  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &meta = (**readResults[0]).meta;
  ASSERT_EQ(meta.userAttrs.size(), 2u);
  ASSERT_EQ(meta.userAttrs.at("model"), "example-v3");
  ASSERT_EQ(meta.userAttrs.at("layer"), "42");
}

TEST_F(KvCacheClientTest, WriteWithParentKey) {
  // Write root node
  std::vector<uint8_t> rootData;
  generateRandomData(rootData, randomCRSize());

  std::vector<uint8_t> rootBuf(64 * 1024, 0);
  memcpy(rootBuf.data(), rootData.data(), rootData.size());
  auto rootRdma = net::RDMABuf::createFromUserBuffer(rootBuf.data(), rootBuf.size());

  KvBlobUpdate rootUpdate(KvBlobKey("tree-root", "tree-root", 0), rootRdma, rootData.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr1 = folly::coro::blockingWait(kvClient_->write(kTestTable, {&rootUpdate, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  // Write child node with parentKey
  std::vector<uint8_t> childData;
  generateRandomData(childData, randomCRSize());

  std::vector<uint8_t> childBuf(64 * 1024, 0);
  memcpy(childBuf.data(), childData.data(), childData.size());
  auto childRdma = net::RDMABuf::createFromUserBuffer(childBuf.data(), childBuf.size());

  KvBlobKey parentKey("tree-root", "tree-root", 0);
  KvBlobUpdate childUpdate(KvBlobKey("tree-child", "tree-root", 1), childRdma, childData.size(), parentKey);
  FAULT_INJECTION_SET(5, 2);
  auto wr2 = folly::coro::blockingWait(kvClient_->write(kTestTable, {&childUpdate, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  // Read child and verify tree metadata
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("tree-child", "tree-root", 1);
  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &meta = (**readResults[0]).meta;
  ASSERT_EQ(meta.depth, 1u);
  ASSERT_EQ(meta.root, "tree-root");
  ASSERT_FALSE(meta.parentKey.empty());
  ASSERT_EQ(meta.parentKey, "tree-root");
}

// ============================================================================
// Misc tests
// ============================================================================

TEST_F(KvCacheClientTest, RemoveThenRewrite) {
  // Write
  std::vector<uint8_t> data1;
  generateRandomData(data1, randomCRSize());

  std::vector<uint8_t> bufData1(64 * 1024, 0);
  memcpy(bufData1.data(), data1.data(), data1.size());
  auto rdmaBuf1 = net::RDMABuf::createFromUserBuffer(bufData1.data(), bufData1.size());

  KvBlobUpdate update1(KvBlobKey("rm-rewrite", "rm-rewrite", 0), rdmaBuf1, data1.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr1 = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update1, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  // Remove
  KvBlobKey removeKey("rm-rewrite", "rm-rewrite", 0);
  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Re-write with different data
  std::vector<uint8_t> data2;
  generateRandomData(data2, randomCRSize());

  std::vector<uint8_t> bufData2(64 * 1024, 0);
  memcpy(bufData2.data(), data2.data(), data2.size());
  auto rdmaBuf2 = net::RDMABuf::createFromUserBuffer(bufData2.data(), bufData2.size());

  KvBlobUpdate update2(KvBlobKey("rm-rewrite", "rm-rewrite", 0), rdmaBuf2, data2.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr2 = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update2, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  // Read back
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("rm-rewrite", "rm-rewrite", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value());

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data2.size());
  ASSERT_EQ(memcmp(readBufData.data(), data2.data(), data2.size()), 0);
}

// ============================================================================
// KvCacheListTest — list tests merged into 1 TEST_F (own cluster)
// ============================================================================

class KvCacheListTest : public KvCacheTestBase {
 protected:
  void SetUp() override {
    crServers_ = 2;
    pickEcParams(ecData_, ecParity_, ecServers_);
    initCluster(clusterConfig_,
                cluster_,
                crTableId_,
                ecTableId_,
                crChains_,
                ecChains_,
                fsClient_,
                kvClient_,
                kvConfig_,
                storageConfig_,
                crServers_,
                ecData_,
                ecParity_,
                ecServers_);
  }

  void TearDown() override { destroyCluster(kvClient_, fsClient_, cluster_); }

  ClusterConfig clusterConfig_;
  std::unique_ptr<Cluster> cluster_;
  flat::ChainTableId crTableId_;
  flat::ChainTableId ecTableId_;
  std::vector<flat::ChainId> crChains_;
  std::vector<flat::ChainId> ecChains_;
  std::shared_ptr<client::fs::Client> fsClient_;
  std::unique_ptr<KvCacheClient> kvClient_;
  KvCacheClientConfig kvConfig_;
  StorageClient::Config storageConfig_;
  uint32_t crServers_;
  uint32_t ecData_;
  uint32_t ecParity_;
  uint32_t ecServers_;
};

TEST_F(KvCacheListTest, ListBlobsAllScenarios) {
  // --- ListBlobsEmpty ---
  {
    SCOPED_TRACE("ListBlobsEmpty");
    auto chainId = crChains_[0];
    FAULT_INJECTION_SET(5, 2);
    auto listResult = folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, chainId));
    ASSERT_OK(listResult);
    ASSERT_EQ(listResult->blobs.size(), 0u);
    ASSERT_FALSE(listResult->nextCursor.has_value());
  }

  // --- ListBlobsBasic ---
  {
    SCOPED_TRACE("ListBlobsBasic");
    const int numBlobs = 3;
    std::vector<std::string> keys = {"list-a", "list-b", "list-c"};

    for (auto &key : keys) {
      std::vector<uint8_t> data;
      generateRandomData(data, randomCRSize());

      std::vector<uint8_t> bufData(64 * 1024, 0);
      memcpy(bufData.data(), data.data(), data.size());
      auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

      KvBlobUpdate update(KvBlobKey(key, key, 0), rdmaBuf, data.size());
      FAULT_INJECTION_SET(5, 2);
      auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
      ASSERT_EQ(wr.size(), 1u);
      ASSERT_OK(wr[0]);
    }

    // List all blobs across all CR chains
    std::vector<KvBlobInfo> allBlobs;
    for (auto &chainId : crChains_) {
      FAULT_INJECTION_SET(5, 2);
      auto listResult = folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, chainId));
      ASSERT_OK(listResult);
      for (auto &blob : listResult->blobs) {
        allBlobs.push_back(std::move(blob));
      }
    }

    ASSERT_EQ(allBlobs.size(), (size_t)numBlobs);

    std::set<std::string> foundKeys;
    for (auto &blob : allBlobs) {
      foundKeys.insert(blob.key.key);
      // Verify non-serialized fields populated by deserializeFromChunkMeta
      ASSERT_NE(blob.meta.etag, ETag()) << "etag should be set for " << blob.key.key;
      ASSERT_NE(blob.meta.createTime, UtcTime{}) << "createTime should be set for " << blob.key.key;
      ASSERT_NE(blob.meta.accessTimestamp, AccessTimestamp{}) << "accessTimestamp should be set for " << blob.key.key;
    }
    for (auto &key : keys) {
      ASSERT_TRUE(foundKeys.count(key)) << "Key not found in list: " << key;
    }
  }

  // --- ListBlobsPagination ---
  {
    SCOPED_TRACE("ListBlobsPagination");
    std::vector<std::string> keys = {"page-1", "page-2", "page-3"};

    for (auto &key : keys) {
      std::vector<uint8_t> data;
      generateRandomData(data, randomCRSize());

      std::vector<uint8_t> bufData(64 * 1024, 0);
      memcpy(bufData.data(), data.data(), data.size());
      auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

      KvBlobUpdate update(KvBlobKey(key, key, 0), rdmaBuf, data.size());
      FAULT_INJECTION_SET(5, 2);
      auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
      ASSERT_EQ(wr.size(), 1u);
      ASSERT_OK(wr[0]);
    }

    // Find chain with most blobs for pagination testing
    flat::ChainId targetChain;
    size_t maxCount = 0;
    for (auto &chainId : crChains_) {
      FAULT_INJECTION_SET(5, 2);
      auto listResult = folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, chainId));
      ASSERT_OK(listResult);
      if (listResult->blobs.size() > maxCount) {
        maxCount = listResult->blobs.size();
        targetChain = chainId;
      }
    }
    ASSERT_GE(maxCount, 1u) << "No chain contains the written blobs";

    // Paginate with maxResults=1
    std::vector<KvBlobInfo> collected;
    std::optional<ListCursor> cursor;
    for (int page = 0; page < 10; page++) {
      FAULT_INJECTION_SET(5, 2);
      auto listResult = folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, targetChain, cursor, 1));
      ASSERT_OK(listResult);
      for (auto &blob : listResult->blobs) {
        collected.push_back(std::move(blob));
      }
      if (!listResult->nextCursor) break;
      cursor = listResult->nextCursor;
    }

    ASSERT_EQ(collected.size(), maxCount);
    std::set<std::string> collectedKeys;
    for (auto &blob : collected) {
      ASSERT_TRUE(collectedKeys.insert(blob.key.key).second) << "Duplicate key: " << blob.key.key;
    }
  }

  // --- ListThenConditionalRemove ---
  {
    SCOPED_TRACE("ListThenConditionalRemove");
    std::vector<uint8_t> data;
    generateRandomData(data, randomCRSize());

    std::vector<uint8_t> bufData(64 * 1024, 0);
    memcpy(bufData.data(), data.data(), data.size());
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

    KvBlobUpdate update(KvBlobKey("list-rm", "list-rm", 0), rdmaBuf, data.size());
    FAULT_INJECTION_SET(5, 2);
    auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    ASSERT_EQ(wr.size(), 1u);
    ASSERT_OK(wr[0]);

    // Find the blob via list
    KvBlobInfo foundBlob;
    bool foundIt = false;
    for (auto &chainId : crChains_) {
      FAULT_INJECTION_SET(5, 2);
      auto listResult = folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, chainId));
      ASSERT_OK(listResult);
      for (auto &blob : listResult->blobs) {
        if (blob.key.key == "list-rm") {
          foundBlob = blob;
          foundIt = true;
          break;
        }
      }
      if (foundIt) break;
    }
    ASSERT_TRUE(foundIt);

    // Use listed blob info for conditional remove
    FAULT_INJECTION_SET(5, 2);
    auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&foundBlob, 1}));
    ASSERT_EQ(rmResults.size(), 1u);
    // Under fault injection, a transaction retry may find the meta chunk already
    // deleted by the first attempt → kChunkNotFound (non-retryable permanent error).
    // Both OK and kChunkNotFound mean the blob was successfully removed.
    ASSERT_TRUE(rmResults[0] || rmResults[0].error().code() == StorageClientCode::kChunkNotFound)
        << rmResults[0].error().describe() << STACK_TRACE;

    // Read should return not found
    std::vector<uint8_t> readBufData(64 * 1024, 0);
    auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
    KvBlobReadReq readReq(KvBlobKey("list-rm", "list-rm", 0), readBuf);

    FAULT_INJECTION_SET(5, 2);
    auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
    ASSERT_EQ(readResults.size(), 1u);
    ASSERT_OK(readResults[0]);
    ASSERT_FALSE(readResults[0]->has_value());
  }

  // --- ListBlobsWithTargetId ---
  {
    SCOPED_TRACE("ListBlobsWithTargetId");

    // Write a blob
    std::vector<uint8_t> data;
    generateRandomData(data, randomCRSize());

    std::vector<uint8_t> bufData(64 * 1024, 0);
    memcpy(bufData.data(), data.data(), data.size());
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

    KvBlobUpdate update(KvBlobKey("list-target", "list-target", 0), rdmaBuf, data.size());
    FAULT_INJECTION_SET(5, 2);
    auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    ASSERT_EQ(wr.size(), 1u);
    ASSERT_OK(wr[0]);

    // Find which chain has the blob
    flat::ChainId blobChain;
    bool found = false;
    for (auto &chainId : crChains_) {
      auto listResult = folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, chainId));
      ASSERT_OK(listResult);
      for (auto &blob : listResult->blobs) {
        if (blob.key.key == "list-target") {
          blobChain = chainId;
          found = true;
          break;
        }
      }
      if (found) break;
    }
    ASSERT_TRUE(found);

    // Get target IDs for this chain from routing info
    auto routingInfo = cluster_->getRoutingInfo();
    ASSERT_TRUE(routingInfo);
    auto *chainInfo = routingInfo->getChain(blobChain);
    ASSERT_NE(chainInfo, nullptr);
    ASSERT_GE(chainInfo->targets.size(), 1u);

    // List with a valid targetId — should return same results
    auto validTargetId = chainInfo->targets[0].targetId;
    auto listWithTarget =
        folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, blobChain, std::nullopt, 1000, {validTargetId}));
    ASSERT_OK(listWithTarget);
    bool foundInTargetList = false;
    for (auto &blob : listWithTarget->blobs) {
      if (blob.key.key == "list-target") {
        foundInTargetList = true;
        break;
      }
    }
    ASSERT_TRUE(foundInTargetList);

    // List with each target — all should succeed (CR chain has replicas)
    for (auto &target : chainInfo->targets) {
      auto result =
          folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, blobChain, std::nullopt, 1000, {target.targetId}));
      ASSERT_OK(result);
    }

    // List with an invalid targetId — should fail with routing error
    auto invalidTargetId = flat::TargetId(999999);
    auto listWithInvalid =
        folly::coro::blockingWait(kvClient_->listBlobs(kTestTable, blobChain, std::nullopt, 1000, {invalidTargetId}));
    ASSERT_FALSE(listWithInvalid) << "listBlobs with invalid targetId should fail";
  }
}

// ============================================================================
// KvCacheFragmentLossTest — fragment loss tests (per-test cluster init)
// ============================================================================

class KvCacheFragmentLossTest : public KvCacheTestBase {
 protected:
  void SetUp() override {
    crServers_ = 2;
    pickEcParams(ecData_, ecParity_, ecServers_);
    initCluster(clusterConfig_,
                cluster_,
                crTableId_,
                ecTableId_,
                crChains_,
                ecChains_,
                fsClient_,
                kvClient_,
                kvConfig_,
                storageConfig_,
                crServers_,
                ecData_,
                ecParity_,
                ecServers_);
  }

  void TearDown() override { destroyCluster(kvClient_, fsClient_, cluster_); }

  ClusterConfig clusterConfig_;
  std::unique_ptr<Cluster> cluster_;
  flat::ChainTableId crTableId_;
  flat::ChainTableId ecTableId_;
  std::vector<flat::ChainId> crChains_;
  std::vector<flat::ChainId> ecChains_;
  std::shared_ptr<client::fs::Client> fsClient_;
  std::unique_ptr<KvCacheClient> kvClient_;
  KvCacheClientConfig kvConfig_;
  StorageClient::Config storageConfig_;
  uint32_t crServers_;
  uint32_t ecData_;
  uint32_t ecParity_;
  uint32_t ecServers_;
};

TEST_F(KvCacheFragmentLossTest, ReadECWithFragmentLoss) {
  auto k = ecData_;
  auto m = ecParity_;

  // Write EC blob with all servers up
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("ec-frag-loss", "ec-frag-loss", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // Stop last EC server (a parity fragment server)
  size_t serverIdx = crServers_ + ecServers_ - 1;
  auto stopResult = cluster_->stopStorage(serverIdx);
  ASSERT_OK(stopResult);
  auto stoppedNodeId = *stopResult;

  // Wait for node status to reflect disconnection
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}, flat::NodeStatus::HEARTBEAT_FAILED));

  // Read should still succeed via EC recovery (k fragments suffice)
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("ec-frag-loss", "ec-frag-loss", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);

  // Restart server and wait for recovery
  ASSERT_OK(cluster_->restartStorage(serverIdx));
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(stoppedNodeId)));
}

TEST_F(KvCacheFragmentLossTest, ReadECWithMultipleFragmentLoss) {
  auto k = ecData_;
  auto m = ecParity_;

  // Write EC blob
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("ec-multi-loss", "ec-multi-loss", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // Stop all m parity servers (the last m EC servers)
  std::vector<flat::NodeId> stoppedNodes;
  for (uint32_t i = 0; i < m; i++) {
    size_t serverIdx = crServers_ + ecServers_ - 1 - i;
    auto stopResult = cluster_->stopStorage(serverIdx);
    ASSERT_OK(stopResult);
    stoppedNodes.push_back(*stopResult);
  }

  // Wait for all stopped nodes to be detected
  ASSERT_TRUE(cluster_->waitStorageNodeStatus(stoppedNodes, flat::NodeStatus::HEARTBEAT_FAILED));

  // Read should succeed — exactly k data fragments remain
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("ec-multi-loss", "ec-multi-loss", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);

  // Restart all stopped servers
  for (auto nodeId : stoppedNodes) {
    auto &allNodes = cluster_->nodeIds();
    size_t idx = std::find(allNodes.begin(), allNodes.end(), nodeId) - allNodes.begin();
    ASSERT_OK(cluster_->restartStorage(idx));
  }
  ASSERT_TRUE(cluster_->waitStorageNodeStatus(stoppedNodes));
  for (auto nodeId : stoppedNodes) {
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(nodeId)));
  }
}

TEST_F(KvCacheFragmentLossTest, ReadECUnrecoverable) {
  auto k = ecData_;
  auto m = ecParity_;

  // Write EC blob
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("ec-unrecov", "ec-unrecov", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // Stop m+1 EC servers — exceeds parity tolerance
  std::vector<flat::NodeId> stoppedNodes;
  for (uint32_t i = 0; i < m + 1; i++) {
    size_t serverIdx = crServers_ + ecServers_ - 1 - i;
    auto stopResult = cluster_->stopStorage(serverIdx);
    ASSERT_OK(stopResult);
    stoppedNodes.push_back(*stopResult);
  }

  ASSERT_TRUE(cluster_->waitStorageNodeStatus(stoppedNodes, flat::NodeStatus::HEARTBEAT_FAILED));

  // Read should fail — not enough fragments for recovery
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("ec-unrecov", "ec-unrecov", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_FALSE(readResults[0].hasValue()) << "Read should fail with m+1 fragments lost";

  // Restart all stopped servers
  for (auto nodeId : stoppedNodes) {
    auto &allNodes = cluster_->nodeIds();
    size_t idx = std::find(allNodes.begin(), allNodes.end(), nodeId) - allNodes.begin();
    ASSERT_OK(cluster_->restartStorage(idx));
  }
  ASSERT_TRUE(cluster_->waitStorageNodeStatus(stoppedNodes));
  for (auto nodeId : stoppedNodes) {
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(nodeId)));
  }
}

TEST_F(KvCacheFragmentLossTest, ReconstructOnReadRepairsMissingFragment) {
  auto k = ecData_;
  auto m = ecParity_;

  // Stop 1 EC server BEFORE writing
  size_t serverIdx = crServers_ + ecServers_ - 1;
  auto stopResult = cluster_->stopStorage(serverIdx);
  ASSERT_OK(stopResult);
  auto stoppedNodeId = *stopResult;
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}, flat::NodeStatus::HEARTBEAT_FAILED));

  // Create a second client with max_tolerated_failures=1
  ClientWithConfig tolerantClient;
  tolerantClient.storageConfig = createStorageConfig();
  tolerantClient.config = KvCacheClientConfig();
  tolerantClient.config.set_max_tolerated_failures(1);
  tolerantClient.config.set_enable_reconstruct_on_read(false);
  KvTableConfig tableConfig;
  tableConfig.set_chains_per_tree(4);
  tableConfig.set_cr_chain_table_id(crTableId_);
  tableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tableConfig, ecTableId_, ecData_, ecParity_);
  tableConfig.set_max_tolerated_failures(std::optional<uint32_t>(1));
  setTableConfig(tolerantClient.config, kTestTable, tableConfig);
  tolerantClient.client =
      std::make_unique<KvCacheClient>(tolerantClient.config, tolerantClient.storageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(tolerantClient.client->start(folly::getGlobalCPUExecutor()));

  // Write EC blob via tolerant client — 1 fragment write fails but is tolerated
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("reconstruct-repair", "reconstruct-repair", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(tolerantClient.client->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  tolerantClient.client->stop();
  tolerantClient.client.reset();

  // Restart the stopped server — fragment is still missing on disk
  ASSERT_OK(cluster_->restartStorage(serverIdx));
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(stoppedNodeId)));

  // Read via default client (enable_reconstruct_on_read=true by default)
  // Should recover via EC and trigger reconstructOnRead to repair the missing fragment
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("reconstruct-repair", "reconstruct-repair", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);

  // Wait briefly for async reconstructOnRead to complete
  std::this_thread::sleep_for(std::chrono::seconds(2));

  // Second read — if reconstruct repaired the fragment, this should succeed
  // without needing full scan (all fragments now present)
  std::vector<uint8_t> readBufData2(totalBufSize, 0);
  auto readBuf2 = net::RDMABuf::createFromUserBuffer(readBufData2.data(), readBufData2.size());
  KvBlobReadReq readReq2(KvBlobKey("reconstruct-repair", "reconstruct-repair", 0), readBuf2);

  FAULT_INJECTION_SET(5, 2);
  auto readResults2 = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq2, 1}, false));
  ASSERT_EQ(readResults2.size(), 1u);
  ASSERT_OK(readResults2[0]);

  auto &rsp2 = **readResults2[0];
  ASSERT_EQ(rsp2.dataLength, data.size());
  ASSERT_EQ(memcmp(readBufData2.data(), data.data(), data.size()), 0);
}

TEST_F(KvCacheFragmentLossTest, ReconstructOnReadDisabled) {
  auto k = ecData_;
  auto m = ecParity_;

  // Stop 1 EC server BEFORE writing
  size_t serverIdx = crServers_ + ecServers_ - 1;
  auto stopResult = cluster_->stopStorage(serverIdx);
  ASSERT_OK(stopResult);
  auto stoppedNodeId = *stopResult;
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}, flat::NodeStatus::HEARTBEAT_FAILED));

  // Create tolerant client (max_tolerated_failures=1) to write with a missing fragment
  ClientWithConfig tolerantClient;
  tolerantClient.storageConfig = createStorageConfig();
  tolerantClient.config = KvCacheClientConfig();
  tolerantClient.config.set_max_tolerated_failures(1);
  tolerantClient.config.set_enable_reconstruct_on_read(false);
  KvTableConfig tableConfig;
  tableConfig.set_chains_per_tree(4);
  tableConfig.set_cr_chain_table_id(crTableId_);
  tableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tableConfig, ecTableId_, ecData_, ecParity_);
  tableConfig.set_max_tolerated_failures(std::optional<uint32_t>(1));
  setTableConfig(tolerantClient.config, kTestTable, tableConfig);
  tolerantClient.client =
      std::make_unique<KvCacheClient>(tolerantClient.config, tolerantClient.storageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(tolerantClient.client->start(folly::getGlobalCPUExecutor()));

  // Write EC blob — 1 fragment missing
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), k, m);

  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("no-reconstruct", "no-reconstruct", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(tolerantClient.client->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  tolerantClient.client->stop();
  tolerantClient.client.reset();

  // Restart server — fragment still missing on disk
  ASSERT_OK(cluster_->restartStorage(serverIdx));
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(stoppedNodeId)));

  // Create a reader client with reconstruct-on-read DISABLED
  ClientWithConfig noReconClient;
  noReconClient.storageConfig = createStorageConfig();
  noReconClient.config = KvCacheClientConfig();
  noReconClient.config.set_enable_reconstruct_on_read(false);
  KvTableConfig noReconTableConfig;
  noReconTableConfig.set_chains_per_tree(4);
  noReconTableConfig.set_cr_chain_table_id(crTableId_);
  noReconTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(noReconTableConfig, ecTableId_, ecData_, ecParity_);
  noReconTableConfig.set_enable_reconstruct_on_read(std::optional<bool>(false));
  setTableConfig(noReconClient.config, kTestTable, noReconTableConfig);
  noReconClient.client =
      std::make_unique<KvCacheClient>(noReconClient.config, noReconClient.storageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(noReconClient.client->start(folly::getGlobalCPUExecutor()));

  // Read should succeed via EC recovery but NOT repair the missing fragment
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("no-reconstruct", "no-reconstruct", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(noReconClient.client->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);

  // Wait a bit, then read again — fragment should still be missing (no reconstruct happened)
  std::this_thread::sleep_for(std::chrono::seconds(2));

  std::vector<uint8_t> readBufData2(totalBufSize, 0);
  auto readBuf2 = net::RDMABuf::createFromUserBuffer(readBufData2.data(), readBufData2.size());
  KvBlobReadReq readReq2(KvBlobKey("no-reconstruct", "no-reconstruct", 0), readBuf2);

  FAULT_INJECTION_SET(5, 2);
  auto readResults2 = folly::coro::blockingWait(noReconClient.client->read(kTestTable, {&readReq2, 1}, false));
  ASSERT_EQ(readResults2.size(), 1u);
  ASSERT_OK(readResults2[0]);

  // Data should still be correct (recovered via EC each time)
  auto &rsp2 = **readResults2[0];
  ASSERT_EQ(rsp2.dataLength, data.size());
  ASSERT_EQ(memcmp(readBufData2.data(), data.data(), data.size()), 0);

  noReconClient.client->stop();
  noReconClient.client.reset();
}

// Regression test for: writeECFragments Round 2 used FailIfExists on ETagMismatch,
// but should use CAS with server-returned etag.
//
// Scenario:
//   1. Stop 1 EC server, write EC with max_tolerated_failures=1 → 1 fragment missing
//   2. Restart server, overwrite same key with a new EC blob (all servers up)
//   3. The overwrite's Step 3 uses MetaChunk.etag as expectedTag for CAS on fragments.
//      The fragment on the previously-stopped server was never written (ChunkNotFound),
//      while all other fragments have the old etag → CAS succeeds on those.
//      But if a prior write left a STALE fragment (different etag), CAS fails → Round 2.
//      Round 2 must use CAS with server-returned etag, not FailIfExists.
//
// To reliably trigger stale-fragment scenario:
//   1. Write EC blob A (all servers) → all fragments have etag=A
//   2. Stop 1 EC server
//   3. Overwrite with blob B (tolerant client) → k+m-1 fragments updated to etag=B,
//      1 fragment still has etag=A (server was down, failure tolerated)
//   4. MetaChunk.etag = B, but 1 stale fragment has etag=A
//   5. Restart server, overwrite with blob C → Step 3 uses expectedTag=B,
//      but the stale fragment has etag=A → CAS ETagMismatch → Round 2 triggered
TEST_F(KvCacheFragmentLossTest, OverwriteECAfterTolerantWrite) {
  auto k = ecData_;
  auto m = ecParity_;

  // Step 1: Write first EC blob with all servers up
  std::vector<uint8_t> data1;
  generateRandomData(data1, randomECSize());
  auto totalBufSize = ecBufSize(data1.size(), k, m);

  std::vector<uint8_t> buf1(totalBufSize, 0);
  memcpy(buf1.data(), data1.data(), data1.size());
  auto rdma1 = net::RDMABuf::createFromUserBuffer(buf1.data(), buf1.size());

  KvBlobUpdate update1(KvBlobKey("ow-tolerant", "ow-tolerant", 0), rdma1, data1.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr1 = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update1, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  // Step 2: Stop 1 EC server
  size_t serverIdx = crServers_ + ecServers_ - 1;
  auto stopResult = cluster_->stopStorage(serverIdx);
  ASSERT_OK(stopResult);
  auto stoppedNodeId = *stopResult;
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}, flat::NodeStatus::HEARTBEAT_FAILED));

  // Step 3: Overwrite with blob B using tolerant client (max_tolerated_failures=1)
  // The stopped server's fragment keeps etag=A while all others advance to etag=B
  ClientWithConfig tolerantClient;
  tolerantClient.storageConfig = createStorageConfig();
  tolerantClient.config = KvCacheClientConfig();
  tolerantClient.config.set_max_tolerated_failures(1);
  tolerantClient.config.set_overwrite_existing_after(0_s);
  KvTableConfig tolerantTableConfig;
  tolerantTableConfig.set_chains_per_tree(4);
  tolerantTableConfig.set_cr_chain_table_id(crTableId_);
  tolerantTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tolerantTableConfig, ecTableId_, ecData_, ecParity_);
  tolerantTableConfig.set_max_tolerated_failures(std::optional<uint32_t>(1));
  tolerantTableConfig.set_overwrite_existing_after(std::optional<Duration>(0_s));
  setTableConfig(tolerantClient.config, kTestTable, tolerantTableConfig);
  tolerantClient.client =
      std::make_unique<KvCacheClient>(tolerantClient.config, tolerantClient.storageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(tolerantClient.client->start(folly::getGlobalCPUExecutor()));

  std::vector<uint8_t> data2;
  generateRandomData(data2, randomECSize());
  auto bufSize2 = ecBufSize(data2.size(), k, m);

  std::vector<uint8_t> buf2(bufSize2, 0);
  memcpy(buf2.data(), data2.data(), data2.size());
  auto rdma2 = net::RDMABuf::createFromUserBuffer(buf2.data(), buf2.size());

  KvBlobUpdate update2(KvBlobKey("ow-tolerant", "ow-tolerant", 0), rdma2, data2.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr2 = folly::coro::blockingWait(tolerantClient.client->write(kTestTable, {&update2, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);

  tolerantClient.client->stop();
  tolerantClient.client.reset();

  // Step 4: Restart server — stale fragment (etag=A) is back online
  ASSERT_OK(cluster_->restartStorage(serverIdx));
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({stoppedNodeId}));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(stoppedNodeId)));

  // Step 5: Overwrite with blob C using default client (overwrite_existing_after=0)
  // This triggers the bug: expectedTag=B, but stale fragment has etag=A
  // Round 1 CAS fails → Round 2 must use CAS(etag=A), NOT FailIfExists
  KvCacheClientConfig owConfig;
  owConfig.set_overwrite_existing_after(0_s);
  KvTableConfig owTableConfig;
  owTableConfig.set_chains_per_tree(4);
  owTableConfig.set_cr_chain_table_id(crTableId_);
  owTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(owTableConfig, ecTableId_, ecData_, ecParity_);
  owTableConfig.set_overwrite_existing_after(std::optional<Duration>(0_s));
  setTableConfig(owConfig, kTestTable, owTableConfig);
  auto owStorageConfig = createStorageConfig();
  auto owClient = std::make_unique<KvCacheClient>(owConfig, owStorageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(owClient->start(folly::getGlobalCPUExecutor()));

  std::vector<uint8_t> data3;
  generateRandomData(data3, randomECSize());
  auto bufSize3 = ecBufSize(data3.size(), k, m);

  std::vector<uint8_t> buf3(bufSize3, 0);
  memcpy(buf3.data(), data3.data(), data3.size());
  auto rdma3 = net::RDMABuf::createFromUserBuffer(buf3.data(), buf3.size());

  KvBlobUpdate update3(KvBlobKey("ow-tolerant", "ow-tolerant", 0), rdma3, data3.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr3 = folly::coro::blockingWait(owClient->write(kTestTable, {&update3, 1}));
  ASSERT_EQ(wr3.size(), 1u);
  ASSERT_OK(wr3[0]);

  // Verify data by reading back
  auto readBufSize = ecBufSize(data3.size(), k, m);
  std::vector<uint8_t> readBufData(readBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("ow-tolerant", "ow-tolerant", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(owClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data3.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), data3.data(), data3.size()), 0);

  owClient->stop();
}

// ============================================================================
// GcInfo serialized size sanity check
// ============================================================================

TEST(KvCacheGcInfoTest, SerializedSizeFitsInMaxGcChunkSize) {
  // GcChunk has fixed-schema fields, so its serialized size is bounded.
  // Verify that the actual serialized size fits in kMaxGcChunkSize (4096).
  auto gcInfo = KvCacheGcInfo::create(ETag(Uuid::random().asString()), true);
  auto buf = serde::serializeBytes(gcInfo);
  ASSERT_LE(buf.size(), kMaxGcChunkSize) << "GcInfo serialized size " << buf.size() << " exceeds kMaxGcChunkSize "
                                         << kMaxGcChunkSize;
}

// Build a self-describing EC group at a given location for unit tests.
static KvCacheEcGroup makeEcGroup(uint32_t table, uint32_t groupId, uint8_t k = 3, uint8_t m = 2, uint8_t offset = 0) {
  KvCacheEcGroup g;
  g.ecChainTable = Varint32{table};
  g.ecChainTableVer = Varint32{1};
  g.ecDataFragments = k;
  g.ecParityFragments = m;
  g.ecGroupId = Varint32{groupId};
  g.ecOffset = offset;
  g.ecEncoding = EncodingType();
  return g;
}

static KvCacheBlobMeta makeEcMeta(const std::vector<KvCacheEcGroup> &groups) {
  KvCacheBlobMeta meta;
  meta.storageType = StorageType::EC;
  meta.etag = ETag(Uuid::random().asString());
  meta.length = 1 << 20;
  meta.ec_groups = groups;
  return meta;
}

// sameEcGroup compares the chain-batch identity (table, version, k, m, groupId), ignoring both
// ecOffset (only rotates fragment→chain assignment within the batch) and ecEncoding. It is a
// best-effort optimization, not a correctness guarantee (see its doc comment).
TEST(KvCacheGcInfoTest, EcGroupSameChainBatch) {
  auto a = makeEcGroup(/*table=*/5, /*groupId=*/7);
  auto b = makeEcGroup(/*table=*/5, /*groupId=*/7);
  ASSERT_TRUE(a.sameEcGroup(b));
  ASSERT_TRUE(a.sameEcGroup(makeEcGroup(5, 7, 3, 2, /*offset=*/0)));
  // Differing only in ecOffset is still the SAME chain batch (offset is not compared).
  ASSERT_TRUE(a.sameEcGroup(makeEcGroup(5, 7, 3, 2, /*offset=*/1)));
  ASSERT_FALSE(a.sameEcGroup(makeEcGroup(5, /*groupId=*/8)));
  ASSERT_FALSE(a.sameEcGroup(makeEcGroup(/*table=*/6, 7)));
}

// A1: forCleanup must record a per-blob blob's actual EC location in removingGroups (using the
// group's own chain table), not as an implicit mapping-based group — otherwise cleanup targets the
// wrong chains and leaks the fragments.
TEST(KvCacheGcInfoTest, ForCleanupImplicitVsPerBlob) {
  // Implicit blob (no ec_groups): implicit slot, mapping-based cleanup.
  auto implicit = makeEcMeta({});
  auto gcImplicit = KvCacheGcInfo::forCleanup(implicit, std::nullopt);
  ASSERT_TRUE(gcImplicit.implicitCleanable());
  ASSERT_EQ(gcImplicit.implicitEtag, implicit.etag);
  ASSERT_TRUE(gcImplicit.removingGroups.empty());

  // Per-blob blob: explicit removingGroups, no implicit slot.
  auto perBlob = makeEcMeta({makeEcGroup(5, 7)});
  auto gcPerBlob = KvCacheGcInfo::forCleanup(perBlob, std::nullopt);
  ASSERT_FALSE(gcPerBlob.implicitExists());
  ASSERT_TRUE(gcPerBlob.implicitEtag.empty());
  ASSERT_EQ(gcPerBlob.removingGroups.size(), 1u);
  ASSERT_TRUE(gcPerBlob.removingGroups[0].sameEcGroup(perBlob.ec_groups[0]));
  ASSERT_EQ(gcPerBlob.removingGroups[0].etag, perBlob.etag);
}

// A2: when a per-blob write's randomly-allocated group collides with the overwritten blob's group
// location, the old group must NOT be recorded in removingGroups (it is overwritten in place);
// otherwise GC would try to delete the just-committed live fragments.
TEST(KvCacheGcInfoTest, ForWriteEcStep1DropsCollidingGroup) {
  auto oldGroup = makeEcGroup(/*table=*/5, /*groupId=*/7);
  auto existingMeta = makeEcMeta({oldGroup});
  ETag newEtag(Uuid::random().asString());

  // Collision: new group occupies the same location as the overwritten group.
  auto gcCollide = KvCacheGcInfo::forEcWriteInProgress(newEtag,
                                                       /*newGroup=*/oldGroup,
                                                       /*usePerBlob=*/true,
                                                       existingMeta,
                                                       std::nullopt);
  ASSERT_EQ(gcCollide.pendingGroups.size(), 1u);
  ASSERT_EQ(gcCollide.pendingGroups[0].etag, newEtag);
  ASSERT_TRUE(gcCollide.pendingGroups[0].sameEcGroup(oldGroup));
  ASSERT_TRUE(gcCollide.removingGroups.empty()) << "colliding old group must be overwritten in place, not cleaned";
  ASSERT_TRUE(gcCollide.implicitEtag.empty()) << "overwritten blob is per-blob, not implicit";

  // No collision: new group at a different location → old group is recorded for cleanup.
  auto newGroup = makeEcGroup(/*table=*/5, /*groupId=*/9);
  auto gcDistinct =
      KvCacheGcInfo::forEcWriteInProgress(newEtag, newGroup, /*usePerBlob=*/true, existingMeta, std::nullopt);
  ASSERT_EQ(gcDistinct.pendingGroups.size(), 1u);
  ASSERT_EQ(gcDistinct.removingGroups.size(), 1u);
  ASSERT_TRUE(gcDistinct.removingGroups[0].sameEcGroup(oldGroup));
  ASSERT_EQ(gcDistinct.removingGroups[0].etag, existingMeta.etag);

  // Per-blob write overwriting an implicit EC blob: implicit etag goes into the implicit slot (started),
  // never the new etag; the new group is pending.
  auto implicitMeta = makeEcMeta({});
  auto gcOverImplicit =
      KvCacheGcInfo::forEcWriteInProgress(newEtag, newGroup, /*usePerBlob=*/true, implicitMeta, std::nullopt);
  ASSERT_EQ(gcOverImplicit.implicitEtag, implicitMeta.etag);
  ASSERT_TRUE(gcOverImplicit.implicitStarted);
  ASSERT_NE(gcOverImplicit.implicitEtag, newEtag);
  ASSERT_EQ(gcOverImplicit.pendingGroups.size(), 1u);
  ASSERT_TRUE(gcOverImplicit.removingGroups.empty());

  // Implicit write (usePerBlob=false): in-progress implicit, ecEtag=newEtag, started=false, no pending.
  auto gcImplicitWrite =
      KvCacheGcInfo::forEcWriteInProgress(newEtag, newGroup, /*usePerBlob=*/false, std::nullopt, std::nullopt);
  ASSERT_EQ(gcImplicitWrite.implicitEtag, newEtag);
  ASSERT_FALSE(gcImplicitWrite.implicitStarted);
  ASSERT_TRUE(gcImplicitWrite.pendingGroups.empty());
}

// Post-commit residual drops the now-live new group and keeps only old fragments to clean.
TEST(KvCacheGcInfoTest, ToPostCommitResidual) {
  auto newGroup = makeEcGroup(5, 9);
  auto oldGroup = makeEcGroup(5, 7);
  ETag newEtag(Uuid::random().asString());
  ETag oldImplicit(Uuid::random().asString());

  // Per-blob write that also overwrote an implicit blob: keep implicit slot + removingGroups, drop pending.
  KvCacheGcInfo perBlob;
  perBlob.implicitEtag = oldImplicit;
  perBlob.implicitStarted = true;
  perBlob.pendingGroups.push_back(newGroup.withEtag(newEtag));
  perBlob.removingGroups.push_back(oldGroup.withEtag(ETag(Uuid::random().asString())));
  auto resPerBlob = perBlob.toEcWriteResidual(/*usePerBlob=*/true);
  ASSERT_TRUE(resPerBlob.pendingGroups.empty());
  ASSERT_EQ(resPerBlob.implicitEtag, oldImplicit);
  ASSERT_TRUE(resPerBlob.implicitStarted);
  ASSERT_EQ(resPerBlob.removingGroups.size(), 1u);
  ASSERT_FALSE(resPerBlob.isFullyCleaned());

  // Implicit write: ecEtag was the just-committed live data → dropped; only removingGroups remain.
  auto implicit = KvCacheGcInfo::create(newEtag, false);
  implicit.removingGroups.push_back(oldGroup.withEtag(ETag(Uuid::random().asString())));
  auto resImplicit = implicit.toEcWriteResidual(/*usePerBlob=*/false);
  ASSERT_TRUE(resImplicit.implicitEtag.empty());
  ASSERT_FALSE(resImplicit.implicitExists());
  ASSERT_EQ(resImplicit.removingGroups.size(), 1u);

  // A residual with nothing left is fully cleaned.
  auto empty = KvCacheGcInfo::create(newEtag, false).toEcWriteResidual(/*usePerBlob=*/false);
  ASSERT_TRUE(empty.isFullyCleaned());
}

// Resolve-based prune: an old group is dropped only when ALL of its resolved chains are covered by
// the new write's chains (overwritten in place). Partial overlap or a resolve failure keeps it.
// This catches the expansion case where a different (table, version) still maps to the same chains —
// which sameEcGroup's tuple check cannot see.
TEST(KvCacheGcInfoTest, PruneFullyCoveredGroups) {
  // pruneFullyCoveredGroups takes zero-copy ECChainsView, so views must point at storage that
  // outlives the call. The routing backing-ptr is irrelevant here (only the slice is read).
  std::vector<flat::ChainId> newChainsVec = {flat::ChainId(10),
                                             flat::ChainId(11),
                                             flat::ChainId(12),
                                             flat::ChainId(13),
                                             flat::ChainId(14)};
  kvcache::detail::ECChainsView newChains{nullptr, std::span<const flat::ChainId>(newChainsVec), 0};

  // Three old groups (distinguished by ecGroupId), each tagged with a distinct etag.
  ETag eCovered(Uuid::random().asString());     // groupId 1: resolves to {10,11,12} ⊆ new → drop
  ETag ePartial(Uuid::random().asString());     // groupId 2: resolves to {10,11,99} ⊄ new → keep
  ETag eUnresolved(Uuid::random().asString());  // groupId 3: resolve fails → keep
  std::vector<KvCacheEcGroup> removing = {
      makeEcGroup(/*table=*/7, /*groupId=*/1).withEtag(eCovered),
      makeEcGroup(/*table=*/7, /*groupId=*/2).withEtag(ePartial),
      makeEcGroup(/*table=*/8, /*groupId=*/3).withEtag(eUnresolved),
  };

  // Backing storage for the resolver's returned views (must outlive pruneFullyCoveredGroups).
  std::vector<flat::ChainId> coveredChains = {flat::ChainId(10), flat::ChainId(11), flat::ChainId(12)};
  std::vector<flat::ChainId> partialChains = {flat::ChainId(10), flat::ChainId(11), flat::ChainId(99)};
  using ChainsView = kvcache::detail::ECChainsView;
  auto resolver = [&](const KvCacheEcGroup &g) -> Result<ChainsView> {
    if (g.ecGroupId.value == 1) return ChainsView{nullptr, std::span<const flat::ChainId>(coveredChains), 0};
    if (g.ecGroupId.value == 2) return ChainsView{nullptr, std::span<const flat::ChainId>(partialChains), 0};
    return makeError(StorageClientCode::kRoutingError, "table gone");
  };

  pruneFullyCoveredGroups(removing, newChains, resolver);

  ASSERT_EQ(removing.size(), 2u);
  ASSERT_EQ(removing[0].etag, ePartial) << "partial overlap must be kept";
  ASSERT_EQ(removing[1].etag, eUnresolved) << "unresolvable group must be kept";
}

// ============================================================================
// Access timestamp update on read
// ============================================================================

TEST_F(KvCacheClientTest, ReadUpdatesAccessTimestamp) {
  // Write a CR blob
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("ts-test", "ts-test", 0), rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Read with skipUpdateAccessTs=true first — baseline timestamps from write.
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("ts-test", "ts-test", 0), readBuf);

  auto skipResults = folly::coro::blockingWait(
      kvClient_->read(kTestTable, {&readReq, 1}, false, std::nullopt, /*skipUpdateAccessTs=*/true));
  ASSERT_EQ(skipResults.size(), 1u);
  ASSERT_OK(skipResults[0]);
  ASSERT_TRUE(skipResults[0]->has_value());

  auto &metaBaseline = (**skipResults[0]).meta;
  auto baselinePrimaryTs = metaBaseline.accessTimestamp.primaryTs();
  auto baselineAccessCount = metaBaseline.accessCount;

  // Sleep 1s so that the full read gets a strictly newer timestamp (second granularity).
  std::this_thread::sleep_for(std::chrono::seconds(1));

  // Full read (metaOnly=false) — should update primaryTs + accessCount
  auto wallBeforeFullRead = static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value());

  auto &meta1 = (**readResults[0]).meta;
  ASSERT_GT(meta1.accessTimestamp.primaryTs(), baselinePrimaryTs) << "full read should advance primaryTs";
  ASSERT_GE(meta1.accessTimestamp.primaryTs(), wallBeforeFullRead)
      << "full read primaryTs should reflect current wall-clock time";
  ASSERT_GT(meta1.accessCount, baselineAccessCount) << "full read should increment accessCount";

  auto primaryTsAfterFullRead = meta1.accessTimestamp.primaryTs();

  // Sleep 1s again for a newer timestamp.
  std::this_thread::sleep_for(std::chrono::seconds(1));

  // MetaOnly read — should update secondaryTs but not primaryTs.
  // NOTE: we do NOT assert that primaryTs stays unchanged or secondaryTs was unchanged after full
  // read, because CR chains have multiple targets and access timestamps are per-target — reads may
  // hit different targets and see different values for the "other" timestamp field.
  auto wallBeforeMetaRead = static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("ts-test", "ts-test", 0);
  auto metaResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(metaResults.size(), 1u);
  ASSERT_OK(metaResults[0]);
  ASSERT_TRUE(metaResults[0]->has_value());

  auto &meta2 = (**metaResults[0]).meta;
  ASSERT_GT(meta2.accessTimestamp.secondaryTs(), primaryTsAfterFullRead)
      << "metaOnly read should update secondaryTs to a newer value";
  ASSERT_GE(meta2.accessTimestamp.secondaryTs(), wallBeforeMetaRead)
      << "metaOnly read secondaryTs should reflect current wall-clock time";

  // Sleep 1s and perform a full read with skipUpdateAccessTs=true — primaryTs and accessCount
  // must not advance further beyond the previous full read.
  auto accessCountAfterFullRead = meta1.accessCount;
  std::this_thread::sleep_for(std::chrono::seconds(1));
  auto untouchedResults = folly::coro::blockingWait(
      kvClient_->read(kTestTable, {&readReq, 1}, /*metaOnly=*/false, std::nullopt, /*skipUpdateAccessTs=*/true));
  ASSERT_EQ(untouchedResults.size(), 1u);
  ASSERT_OK(untouchedResults[0]);
  ASSERT_TRUE(untouchedResults[0]->has_value());
  const auto &untouchedMeta = (**untouchedResults[0]).meta;
  ASSERT_LE(untouchedMeta.accessTimestamp.primaryTs(), primaryTsAfterFullRead)
      << "skipUpdateAccessTs full read must not advance primaryTs";
  ASSERT_LE(untouchedMeta.accessCount, accessCountAfterFullRead)
      << "skipUpdateAccessTs full read must not increment accessCount";
}

TEST_F(KvCacheClientTest, UpdateAllReplicasAccessTimestamp) {
  // Create a client with check_update_all_replicas_access_ts = true.
  ClientWithConfig allReplicaClient;
  allReplicaClient.storageConfig = createStorageConfig();
  allReplicaClient.config = KvCacheClientConfig();
  allReplicaClient.config.set_check_update_all_replicas_access_ts(true);
  KvTableConfig tableConfig;
  tableConfig.set_chains_per_tree(4);
  tableConfig.set_cr_chain_table_id(crTableId_);
  tableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tableConfig, ecTableId_, ecData_, ecParity_);
  setTableConfig(allReplicaClient.config, kTestTable, tableConfig);
  allReplicaClient.client = std::make_unique<KvCacheClient>(allReplicaClient.config,
                                                            allReplicaClient.storageConfig,
                                                            *fsClient_->mgmtd_client());
  ASSERT_OK(allReplicaClient.client->start(folly::getGlobalCPUExecutor()));

  // Write a CR blob.
  std::vector<uint8_t> data;
  auto crSize = randomCRSize();
  generateRandomData(data, crSize);
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("all-replica-ts", "all-replica-ts", 0), rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(allReplicaClient.client->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  std::this_thread::sleep_for(std::chrono::seconds(1));

  // MetaOnly read (check fast path) — exercises dual-target batchRead in checkBatchRead.
  auto wallBeforeCheck = static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  KvBlobReadReq checkReq;
  checkReq.key = KvBlobKey("all-replica-ts", "all-replica-ts", 0);
  auto checkResults =
      folly::coro::blockingWait(allReplicaClient.client->read(kTestTable, {&checkReq, 1}, /*metaOnly=*/true));
  ASSERT_EQ(checkResults.size(), 1u);
  ASSERT_OK(checkResults[0]);
  ASSERT_TRUE(checkResults[0]->has_value());
  auto &checkMeta = (**checkResults[0]).meta;
  ASSERT_GE(checkMeta.accessTimestamp.secondaryTs(), wallBeforeCheck)
      << "check with all-replicas should update secondaryTs";

  std::this_thread::sleep_for(std::chrono::seconds(1));

  // Full read — exercises readCRMetaAllReplicas + readAndValidateCRData.
  auto wallBeforeRead = static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("all-replica-ts", "all-replica-ts", 0), readBuf);
  auto readResults =
      folly::coro::blockingWait(allReplicaClient.client->read(kTestTable, {&readReq, 1}, /*metaOnly=*/false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_TRUE(readResults[0]->has_value());

  auto &readRsp = **readResults[0];
  ASSERT_EQ(readRsp.dataLength, data.size());
  ASSERT_EQ(readRsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0) << "full read data should match written data";
  ASSERT_GE(readRsp.meta.accessTimestamp.primaryTs(), wallBeforeRead)
      << "full read with all-replicas should update primaryTs";

  // Also verify a batch check with a mix of existing and non-existing keys works.
  KvBlobReadReq batchReqs[3];
  batchReqs[0].key = KvBlobKey("all-replica-ts", "all-replica-ts", 0);
  batchReqs[1].key = KvBlobKey("all-replica-ts-noexist", "all-replica-ts-noexist", 0);
  batchReqs[2].key = KvBlobKey("all-replica-ts", "all-replica-ts", 0);
  auto batchResults =
      folly::coro::blockingWait(allReplicaClient.client->read(kTestTable, {batchReqs, 3}, /*metaOnly=*/true));
  ASSERT_EQ(batchResults.size(), 3u);
  ASSERT_OK(batchResults[0]);
  ASSERT_TRUE(batchResults[0]->has_value());
  ASSERT_OK(batchResults[1]);
  ASSERT_FALSE(batchResults[1]->has_value()) << "non-existing key should be not-found";
  ASSERT_OK(batchResults[2]);
  ASSERT_TRUE(batchResults[2]->has_value());

  allReplicaClient.client->stop();
}

// ============================================================================
// Fault injection stress tests for overwrite and remove
// These tests exercise the retry/recovery paths under fault injection.
// They do NOT verify overwrittenMeta/removedMeta (which can be nullopt
// when fault injection causes the initial readCR to see kChunkNotFound).
// The non-fault-injection variants above verify those fields deterministically.
// ============================================================================

TEST_F(KvCacheClientTest, OverwriteCRWithECFaultInjection) {
  KvCacheClientConfig owConfig;
  owConfig.set_overwrite_existing_after(1_s);
  KvTableConfig owTableConfig;
  owTableConfig.set_chains_per_tree(4);
  owTableConfig.set_cr_chain_table_id(crTableId_);
  owTableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(owTableConfig, ecTableId_, ecData_, ecParity_);
  owTableConfig.set_overwrite_existing_after(std::optional<Duration>(1_s));
  setTableConfig(owConfig, kTestTable, owTableConfig);
  auto owStorageConfig = createStorageConfig();
  auto owClient = std::make_unique<KvCacheClient>(owConfig, owStorageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(owClient->start(folly::getGlobalCPUExecutor()));

  // Write CR
  std::vector<uint8_t> smallData;
  generateRandomData(smallData, randomCRSize());
  std::vector<uint8_t> smallBufData(64 * 1024, 0);
  memcpy(smallBufData.data(), smallData.data(), smallData.size());
  auto smallBuf = net::RDMABuf::createFromUserBuffer(smallBufData.data(), smallBufData.size());
  KvBlobUpdate update1(KvBlobKey("fi-cr-to-ec", "fi-cr-to-ec", 0), smallBuf, smallData.size());

  FAULT_INJECTION_SET(5, 2);
  auto wr1 = folly::coro::blockingWait(owClient->write(kTestTable, {&update1, 1}));
  ASSERT_EQ(wr1.size(), 1u);
  ASSERT_OK(wr1[0]);

  std::this_thread::sleep_for(std::chrono::milliseconds(1100));

  // Overwrite with EC
  std::vector<uint8_t> largeData;
  generateRandomData(largeData, randomECSize());
  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(largeData.size(), k, m);
  std::vector<uint8_t> largeBufData(totalBufSize, 0);
  memcpy(largeBufData.data(), largeData.data(), largeData.size());
  auto largeBuf = net::RDMABuf::createFromUserBuffer(largeBufData.data(), largeBufData.size());
  KvBlobUpdate update2(KvBlobKey("fi-cr-to-ec", "fi-cr-to-ec", 0), largeBuf, largeData.size());

  FAULT_INJECTION_SET(5, 2);
  auto wr2 = folly::coro::blockingWait(owClient->write(kTestTable, {&update2, 1}));
  ASSERT_EQ(wr2.size(), 1u);
  ASSERT_OK(wr2[0]);
  ASSERT_EQ(wr2[0]->meta.storageType, StorageType::EC);

  // Read back and verify data
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("fi-cr-to-ec", "fi-cr-to-ec", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(owClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, largeData.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::EC);
  ASSERT_EQ(memcmp(readBufData.data(), largeData.data(), largeData.size()), 0);

  owClient->stop();
}

TEST_F(KvCacheClientTest, RemoveForceCRFaultInjection) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("fi-rm-cr", "fi-rm-cr", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  KvBlobKey removeKey("fi-rm-cr", "fi-rm-cr", 0);
  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Read should return not found
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("fi-rm-cr", "fi-rm-cr", 0), readBuf);
  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

TEST_F(KvCacheClientTest, RemoveForceECFaultInjection) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(data.size(), k, m);
  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("fi-rm-ec", "fi-rm-ec", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  KvBlobKey removeKey("fi-rm-ec", "fi-rm-ec", 0);
  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&removeKey, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  ASSERT_OK(rmResults[0]);

  // Read should return not found
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("fi-rm-ec", "fi-rm-ec", 0), readBuf);
  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

TEST_F(KvCacheClientTest, RemoveConditionalCRFaultInjection) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomCRSize());
  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("fi-rmcond-cr", "fi-rmcond-cr", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Read metadata (no FI — need deterministic meta for conditional remove)
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("fi-rmcond-cr", "fi-rmcond-cr", 0);
  auto metaResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(metaResults.size(), 1u);
  ASSERT_OK(metaResults[0]);
  ASSERT_TRUE(metaResults[0]->has_value());
  auto meta = (**metaResults[0]).meta;

  // Conditional remove with FI
  KvBlobInfo target;
  target.key = KvBlobKey("fi-rmcond-cr", "fi-rmcond-cr", 0);
  target.meta = meta;
  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&target, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  // Under fault injection, a transaction retry may find the meta chunk already
  // deleted by the first attempt → kChunkNotFound (non-retryable permanent error).
  // Both OK and kChunkNotFound mean the blob was successfully removed.
  ASSERT_TRUE(rmResults[0] || rmResults[0].error().code() == StorageClientCode::kChunkNotFound)
      << rmResults[0].error().describe() << STACK_TRACE;

  // Read should return not found
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("fi-rmcond-cr", "fi-rmcond-cr", 0), readBuf);
  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

TEST_F(KvCacheClientTest, RemoveConditionalECFaultInjection) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto k = ecData_;
  auto m = ecParity_;
  auto totalBufSize = ecBufSize(data.size(), k, m);
  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("fi-rmcond-ec", "fi-rmcond-ec", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);

  // Read metadata (no FI — need deterministic meta for conditional remove)
  KvBlobReadReq metaReq;
  metaReq.key = KvBlobKey("fi-rmcond-ec", "fi-rmcond-ec", 0);
  auto metaResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&metaReq, 1}, true));
  ASSERT_EQ(metaResults.size(), 1u);
  ASSERT_OK(metaResults[0]);
  ASSERT_TRUE(metaResults[0]->has_value());
  auto meta = (**metaResults[0]).meta;

  // Conditional remove with FI
  KvBlobInfo target;
  target.key = KvBlobKey("fi-rmcond-ec", "fi-rmcond-ec", 0);
  target.meta = meta;
  FAULT_INJECTION_SET(5, 2);
  auto rmResults = folly::coro::blockingWait(kvClient_->remove(kTestTable, {&target, 1}));
  ASSERT_EQ(rmResults.size(), 1u);
  // Under fault injection, a transaction retry may find the meta chunk already
  // deleted by the first attempt → kChunkNotFound (non-retryable permanent error).
  // Both OK and kChunkNotFound mean the blob was successfully removed.
  ASSERT_TRUE(rmResults[0] || rmResults[0].error().code() == StorageClientCode::kChunkNotFound)
      << rmResults[0].error().describe() << STACK_TRACE;

  // Read should return not found
  std::vector<uint8_t> readBufData(totalBufSize, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("fi-rmcond-ec", "fi-rmcond-ec", 0), readBuf);
  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);
  ASSERT_FALSE(readResults[0]->has_value());
}

// Write a CR blob larger than read_cr_buffer_size, then read with a client
// that has a small read_cr_buffer_size. The read path must detect the
// truncated first read and re-read the DataChunk with the full size.
TEST_F(KvCacheClientTest, ReadCRWithSmallBufferReread) {
  // Use a small read_cr_buffer_size (1KB) so that most CR blobs trigger re-read.
  ClientWithConfig smallBufClient;
  smallBufClient.storageConfig = createStorageConfig();
  smallBufClient.config = KvCacheClientConfig();
  smallBufClient.config.set_read_cr_buffer_size(1_KB);
  KvTableConfig tableConfig;
  tableConfig.set_chains_per_tree(4);
  tableConfig.set_cr_chain_table_id(crTableId_);
  tableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tableConfig, ecTableId_, ecData_, ecParity_);
  setTableConfig(smallBufClient.config, kTestTable, tableConfig);
  smallBufClient.client =
      std::make_unique<KvCacheClient>(smallBufClient.config, smallBufClient.storageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(smallBufClient.client->start(folly::getGlobalCPUExecutor()));

  // Write a CR blob larger than 1KB but below EC threshold (64KB).
  // This guarantees the first readCR with 1KB buffer will truncate,
  // triggering re-read in readImpl.
  auto crSize = folly::Random::rand32(2 * 1024, 63 * 1024);  // [2KB, 63KB]
  std::vector<uint8_t> data;
  generateRandomData(data, crSize);

  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("reread-cr", "reread-cr", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(smallBufClient.client->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);
  ASSERT_EQ(writeResults[0]->meta.storageType, StorageType::CR);

  // Read back via the same client (small read_cr_buffer_size).
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("reread-cr", "reread-cr", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(smallBufClient.client->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(rsp.meta.etag, writeResults[0]->meta.etag);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);

  smallBufClient.client->stop();
}

// Same as above but write a CR blob smaller than read_cr_buffer_size.
// The first readCR should return full data without re-read.
TEST_F(KvCacheClientTest, ReadCRWithSmallBufferNoReread) {
  ClientWithConfig smallBufClient;
  smallBufClient.storageConfig = createStorageConfig();
  smallBufClient.config = KvCacheClientConfig();
  smallBufClient.config.set_read_cr_buffer_size(32_KB);
  KvTableConfig tableConfig;
  tableConfig.set_chains_per_tree(4);
  tableConfig.set_cr_chain_table_id(crTableId_);
  tableConfig.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tableConfig, ecTableId_, ecData_, ecParity_);
  setTableConfig(smallBufClient.config, kTestTable, tableConfig);
  smallBufClient.client =
      std::make_unique<KvCacheClient>(smallBufClient.config, smallBufClient.storageConfig, *fsClient_->mgmtd_client());
  ASSERT_OK(smallBufClient.client->start(folly::getGlobalCPUExecutor()));

  // Write a small CR blob that fits in the 32KB buffer — no re-read needed.
  auto crSize = folly::Random::rand32(1, 16 * 1024);  // [1, 16KB]
  std::vector<uint8_t> data;
  generateRandomData(data, crSize);

  std::vector<uint8_t> bufData(64 * 1024, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobUpdate update(KvBlobKey("no-reread-cr", "no-reread-cr", 0), rdmaBuf, data.size());
  FAULT_INJECTION_SET(5, 2);
  auto writeResults = folly::coro::blockingWait(smallBufClient.client->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);
  ASSERT_EQ(writeResults[0]->meta.storageType, StorageType::CR);

  // Read back — should succeed without re-read.
  std::vector<uint8_t> readBufData(64 * 1024, 0);
  auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
  KvBlobReadReq readReq(KvBlobKey("no-reread-cr", "no-reread-cr", 0), readBuf);

  FAULT_INJECTION_SET(5, 2);
  auto readResults = folly::coro::blockingWait(smallBufClient.client->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(readResults.size(), 1u);
  ASSERT_OK(readResults[0]);

  auto &rsp = **readResults[0];
  ASSERT_EQ(rsp.dataLength, data.size());
  ASSERT_EQ(rsp.meta.storageType, StorageType::CR);
  ASSERT_EQ(rsp.meta.etag, writeResults[0]->meta.etag);
  ASSERT_EQ(memcmp(readBufData.data(), data.data(), data.size()), 0);

  smallBufClient.client->stop();
}

// ============================================================================
// KvCacheGCTest — scanAndGC tests (per-test cluster init)
// ============================================================================

class KvCacheGCTest : public KvCacheTestBase {
 protected:
  void SetUp() override {
    crServers_ = 2;
    pickEcParams(ecData_, ecParity_, ecServers_);
    initCluster(clusterConfig_,
                cluster_,
                crTableId_,
                ecTableId_,
                crChains_,
                ecChains_,
                fsClient_,
                kvClient_,
                kvConfig_,
                storageConfig_,
                crServers_,
                ecData_,
                ecParity_,
                ecServers_);
  }

  void TearDown() override { destroyCluster(kvClient_, fsClient_, cluster_); }

  /// Stop all EC servers and wait for node status to reflect disconnection.
  std::vector<flat::NodeId> stopAllECServers() {
    std::vector<flat::NodeId> stoppedNodes;
    for (uint32_t i = 0; i < ecServers_; i++) {
      size_t serverIdx = crServers_ + i;
      auto stopResult = cluster_->stopStorage(serverIdx);
      EXPECT_TRUE(stopResult) << stopResult.error().describe();
      if (stopResult) {
        stoppedNodes.push_back(*stopResult);
      }
    }
    EXPECT_TRUE(cluster_->waitStorageNodeStatus(stoppedNodes, flat::NodeStatus::HEARTBEAT_FAILED));
    return stoppedNodes;
  }

  /// Restart all stopped EC servers.
  void restartAllECServers(const std::vector<flat::NodeId> &stoppedNodes) {
    for (auto nodeId : stoppedNodes) {
      auto &allNodes = cluster_->nodeIds();
      size_t idx = std::find(allNodes.begin(), allNodes.end(), nodeId) - allNodes.begin();
      ASSERT_OK(cluster_->restartStorage(idx));
    }
    ASSERT_TRUE(cluster_->waitStorageNodeStatus(stoppedNodes));
    for (auto nodeId : stoppedNodes) {
      ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(nodeId)));
    }
  }

  /// Create a second KvCacheClient with custom gc_mark_started_after.
  ClientWithConfig createGCClient(Duration gcMarkStartedAfter) {
    ClientWithConfig c;
    c.storageConfig = createStorageConfig();
    c.config = KvCacheClientConfig();
    // Short retry to avoid long waits on unavailable chains
    c.config.txn_retry().set_max_retry_time(3_s);
    c.config.write_retry().set_max_retry_time(2_s);
    c.config.read_retry().set_max_retry_time(2_s);
    c.config.set_gc_mark_started_after(gcMarkStartedAfter);
    c.config.set_overwrite_existing_after(0_s);
    c.config.set_overwrite_in_progress_after(0_s);
    KvTableConfig tc;
    tc.set_chains_per_tree(4);
    tc.set_cr_chain_table_id(crTableId_);
    tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
    enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);
    setTableConfig(c.config, kTestTable, tc);
    auto mgmtdClient = fsClient_->mgmtd_client();
    c.client = std::make_unique<KvCacheClient>(c.config, c.storageConfig, *mgmtdClient);
    auto startResult = c.client->start(folly::getGlobalCPUExecutor());
    EXPECT_TRUE(startResult) << startResult.error().describe();
    return c;
  }

  ClusterConfig clusterConfig_;
  std::unique_ptr<Cluster> cluster_;
  flat::ChainTableId crTableId_;
  flat::ChainTableId ecTableId_;
  std::vector<flat::ChainId> crChains_;
  std::vector<flat::ChainId> ecChains_;
  std::shared_ptr<client::fs::Client> fsClient_;
  std::unique_ptr<KvCacheClient> kvClient_;
  KvCacheClientConfig kvConfig_;
  StorageClient::Config storageConfig_;
  uint32_t crServers_;
  uint32_t ecData_;
  uint32_t ecParity_;
  uint32_t ecServers_;
};

// Empty chain — scanAndGC finds nothing.
TEST_F(KvCacheGCTest, ScanAndGC_EmptyChain) {
  auto chainId = crChains_[0];
  auto result = folly::coro::blockingWait(kvClient_->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
  ASSERT_OK(result);
  ASSERT_EQ(result->processed, 0u);
  ASSERT_EQ(result->skipped, 0u);
  ASSERT_EQ(result->failed, 0u);
  ASSERT_FALSE(result->nextCursor.has_value());
}

// GcChunk(started=true) residual: simulate a partial remove (del Meta + create GcChunk,
// skip EC cleanup) via injectGcChunkForTest, then scanAndGC cleans up EC fragments.
TEST_F(KvCacheGCTest, ScanAndGC_StartedTrue_Processed) {
  auto k = ecData_;
  auto m = ecParity_;

  // Write EC blob with all servers up.
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), k, m);
  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobKey blobKey("gc-started-true", "gc-started-true", 0);
  KvBlobUpdate update(blobKey, rdmaBuf, data.size());
  auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(writeResults.size(), 1u);
  ASSERT_OK(writeResults[0]);

  // Simulate partial remove: atomically delete MetaChunk + create GcChunk(started=true),
  // leaving EC fragments in place (no stop/restart needed).
  auto injectResult = folly::coro::blockingWait(
      kvClient_->injectGcChunkForTest(kTestTable, blobKey, /*started=*/true, /*deleteMetaChunk=*/true));
  ASSERT_OK(injectResult);

  // Verify via inspect: MetaChunk gone, GcChunk exists.
  auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, blobKey));
  ASSERT_OK(inspectResult);
  ASSERT_FALSE(inspectResult->meta.has_value()) << "MetaChunk should be deleted";
  ASSERT_TRUE(inspectResult->gcInfo.has_value()) << "GcChunk should remain";
  ASSERT_TRUE(inspectResult->gcInfo->implicitCleanable()) << "GcChunk should be started=true";

  // Now scanAndGC should process the residual GcChunk.
  auto chainIds = kvClient_->getAllCRChainIds(kTestTable);
  ASSERT_OK(chainIds);

  GcScanResult totalResult;
  for (auto chainId : *chainIds) {
    auto result = folly::coro::blockingWait(kvClient_->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
    ASSERT_OK(result);
    totalResult.processed += result->processed;
    totalResult.skipped += result->skipped;
    totalResult.failed += result->failed;
  }
  ASSERT_EQ(totalResult.processed, 1u) << "Should process 1 GcChunk";
  ASSERT_EQ(totalResult.skipped, 0u);
  ASSERT_EQ(totalResult.failed, 0u);

  // Verify GcChunk is gone.
  auto inspectResult2 = folly::coro::blockingWait(kvClient_->inspect(kTestTable, blobKey));
  ASSERT_OK(inspectResult2);
  ASSERT_FALSE(inspectResult2->gcInfo.has_value()) << "GcChunk should be removed after scanAndGC";
}

// GcChunk(started=false) residual from a failed writeEC, gc_mark_started_after is large → skip.
TEST_F(KvCacheGCTest, ScanAndGC_StartedFalse_Skip) {
  // Inject GcChunk(started=false) directly.
  // We can't rely on a failed writeEC to create this state: writeEC has a fail-fast chain
  // availability check that returns before writing GcChunk when all EC chains are down.
  auto injectResult = folly::coro::blockingWait(
      kvClient_->injectGcChunkForTest(kTestTable, KvBlobKey("gc-started-false", "gc-started-false", 0)));
  ASSERT_OK(injectResult);

  // Verify GcChunk(started=false) exists via inspect.
  auto inspectResult =
      folly::coro::blockingWait(kvClient_->inspect(kTestTable, KvBlobKey("gc-started-false", "gc-started-false", 0)));
  ASSERT_OK(inspectResult);
  ASSERT_TRUE(inspectResult->gcInfo.has_value()) << "GcChunk should exist after injection";
  ASSERT_FALSE(inspectResult->gcInfo->implicitCleanable()) << "GcChunk should be started=false";

  // Create a GC client with gc_mark_started_after=300s — GcChunk is very recent, should be skipped.
  auto writeClient = createGCClient(300_s);

  auto chainIds = kvClient_->getAllCRChainIds(kTestTable);
  ASSERT_OK(chainIds);

  GcScanResult totalResult;
  for (auto chainId : *chainIds) {
    auto result = folly::coro::blockingWait(writeClient.client->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
    ASSERT_OK(result);
    totalResult.processed += result->processed;
    totalResult.skipped += result->skipped;
    totalResult.failed += result->failed;
  }
  ASSERT_EQ(totalResult.skipped, 1u) << "Should skip 1 recent GcChunk(started=false)";
  ASSERT_EQ(totalResult.processed, 0u);

  // Verify GcChunk is still there.
  auto inspectResult2 =
      folly::coro::blockingWait(kvClient_->inspect(kTestTable, KvBlobKey("gc-started-false", "gc-started-false", 0)));
  ASSERT_OK(inspectResult2);
  ASSERT_TRUE(inspectResult2->gcInfo.has_value()) << "GcChunk should still exist after skip";

  writeClient.client->stop();
}

// GcChunk(started=false) residual, gc_mark_started_after=0 → process (CAS to started=true, clean up).
TEST_F(KvCacheGCTest, ScanAndGC_StartedFalse_Processed) {
  // Inject GcChunk(started=false) directly (see ScanAndGC_StartedFalse_Skip for why we don't use writeEC).
  auto writeClient = createGCClient(0_s);
  auto injectResult = folly::coro::blockingWait(
      writeClient.client->injectGcChunkForTest(kTestTable, KvBlobKey("gc-false-process", "gc-false-process", 0)));
  ASSERT_OK(injectResult);

  // Verify GcChunk(started=false) exists.
  auto inspectResult =
      folly::coro::blockingWait(kvClient_->inspect(kTestTable, KvBlobKey("gc-false-process", "gc-false-process", 0)));
  ASSERT_OK(inspectResult);
  ASSERT_TRUE(inspectResult->gcInfo.has_value()) << "GcChunk should exist after injection";
  ASSERT_FALSE(inspectResult->gcInfo->implicitCleanable()) << "GcChunk should be started=false";

  // scanAndGC with gc_mark_started_after=0 — should CAS to started=true, then clean up.
  auto chainIds = kvClient_->getAllCRChainIds(kTestTable);
  ASSERT_OK(chainIds);

  GcScanResult totalResult;
  for (auto chainId : *chainIds) {
    auto result = folly::coro::blockingWait(writeClient.client->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
    ASSERT_OK(result);
    totalResult.processed += result->processed;
    totalResult.skipped += result->skipped;
    totalResult.failed += result->failed;
  }
  ASSERT_EQ(totalResult.processed, 1u) << "Should process 1 stale GcChunk(started=false)";
  ASSERT_EQ(totalResult.skipped, 0u);
  ASSERT_EQ(totalResult.failed, 0u);

  // Verify GcChunk is gone.
  auto inspectResult2 =
      folly::coro::blockingWait(kvClient_->inspect(kTestTable, KvBlobKey("gc-false-process", "gc-false-process", 0)));
  ASSERT_OK(inspectResult2);
  ASSERT_FALSE(inspectResult2->gcInfo.has_value()) << "GcChunk should be removed after scanAndGC";

  // Second scan should find nothing.
  GcScanResult totalResult2;
  for (auto chainId : *chainIds) {
    auto result = folly::coro::blockingWait(writeClient.client->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
    ASSERT_OK(result);
    totalResult2.processed += result->processed;
  }
  ASSERT_EQ(totalResult2.processed, 0u) << "Second scan should find nothing";

  writeClient.client->stop();
}

// EC servers unavailable during scanAndGC — processGcChunk fails without blocking other GcChunks.
// Uses timing to verify: txn_retry.max_retry_time is set to 30s, but scanAndGC must complete
// well under that — proving processGcChunk errors are not retried by the transaction framework.
TEST_F(KvCacheGCTest, ScanAndGC_ECUnavailable_FailsWithoutBlocking) {
  auto k = ecData_;
  auto m = ecParity_;

  // Write 2 EC blobs with all servers up.
  KvBlobKey keyA("gc-block-a", "gc-block-a", 0);
  KvBlobKey keyB("gc-block-b", "gc-block-b", 0);

  for (auto *key : {&keyA, &keyB}) {
    std::vector<uint8_t> data;
    generateRandomData(data, randomECSize());
    auto totalBufSize = ecBufSize(data.size(), k, m);
    std::vector<uint8_t> bufData(totalBufSize, 0);
    memcpy(bufData.data(), data.data(), data.size());
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

    KvBlobUpdate update(*key, rdmaBuf, data.size());
    auto writeResults = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    ASSERT_EQ(writeResults.size(), 1u);
    ASSERT_OK(writeResults[0]);
  }

  // Create a GC client with LONG transaction retry (30s) but SHORT IO retry (2s).
  // If processGcChunk errors were retried by the transaction framework, scanAndGC would take ~30s.
  // With the kTxnPermanentError fix, it should complete in ~2s (IO retry only, no txn retry).
  ClientWithConfig gcClient;
  gcClient.storageConfig = createStorageConfig();
  gcClient.config = KvCacheClientConfig();
  gcClient.config.txn_retry().set_max_retry_time(30_s);
  gcClient.config.write_retry().set_max_retry_time(2_s);
  gcClient.config.read_retry().set_max_retry_time(2_s);
  gcClient.config.set_gc_mark_started_after(0_s);
  gcClient.config.set_overwrite_existing_after(0_s);
  gcClient.config.set_overwrite_in_progress_after(0_s);
  KvTableConfig tc;
  tc.set_chains_per_tree(4);
  tc.set_cr_chain_table_id(crTableId_);
  tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
  enablePerBlobEc(tc, ecTableId_, ecData_, ecParity_);
  setTableConfig(gcClient.config, kTestTable, tc);
  {
    auto mgmtdClient = fsClient_->mgmtd_client();
    gcClient.client = std::make_unique<KvCacheClient>(gcClient.config, gcClient.storageConfig, *mgmtdClient);
    ASSERT_OK(gcClient.client->start(folly::getGlobalCPUExecutor()));
  }

  // Also create a short-timeout client for remove (to avoid long waits on best-effort EC cleanup).
  auto shortClient = createGCClient(0_s);

  // Stop one EC server — enough to make GC fragment cleanup fail.
  size_t ecIdx = crServers_;  // first EC server
  auto stopResult = cluster_->stopStorage(ecIdx);
  ASSERT_OK(stopResult);
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({*stopResult}, flat::NodeStatus::HEARTBEAT_FAILED));

  // Force remove both blobs — step 1 (del Meta + create GcChunk) succeeds on CR chain,
  // EC fragment cleanup is best-effort and fails, GcChunks(started=true) remain.
  for (auto *key : {&keyA, &keyB}) {
    auto rmResults = folly::coro::blockingWait(shortClient.client->remove(kTestTable, {key, 1}));
    ASSERT_EQ(rmResults.size(), 1u);
    ASSERT_OK(rmResults[0]);
  }

  // Verify GcChunks exist.
  for (auto *key : {&keyA, &keyB}) {
    auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, *key));
    ASSERT_OK(inspectResult);
    ASSERT_FALSE(inspectResult->meta.has_value()) << "MetaChunk should be deleted";
    ASSERT_TRUE(inspectResult->gcInfo.has_value()) << "GcChunk should remain";
    // The removed blob may be implicit (implicit slot, started=true) or per-blob (removingGroups). Both
    // are cleanable — assert the writer-agnostic property, not the implicit-only implicitCleanable().
    ASSERT_FALSE(inspectResult->gcInfo->hasActiveWriterSuspect()) << "GcChunk should be cleanable (no active writer)";
  }

  // scanAndGC with EC servers still down — should fail fast, not block on transaction retries.
  auto chainIds = kvClient_->getAllCRChainIds(kTestTable);
  ASSERT_OK(chainIds);

  auto scanStart = std::chrono::steady_clock::now();
  GcScanResult totalResult;
  for (auto chainId : *chainIds) {
    auto result = folly::coro::blockingWait(gcClient.client->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
    ASSERT_OK(result);  // scanAndGC itself returns OK; individual failures are counted
    totalResult.processed += result->processed;
    totalResult.skipped += result->skipped;
    totalResult.failed += result->failed;
  }
  auto scanElapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - scanStart);

  ASSERT_EQ(totalResult.failed, 2u) << "Both GcChunks should fail (EC unavailable)";
  ASSERT_EQ(totalResult.processed, 0u);
  // With kTxnPermanentError fix: ~2s (IO retry only). Without fix: ~30s (transaction retry).
  ASSERT_LT(scanElapsed.count(), 15) << "scanAndGC should complete without transaction retry, took "
                                     << scanElapsed.count() << "s (txn_retry budget was 30s)";

  // Verify GcChunks are still there (cleanup failed because EC was unavailable).
  for (auto *key : {&keyA, &keyB}) {
    auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, *key));
    ASSERT_OK(inspectResult);
    ASSERT_TRUE(inspectResult->gcInfo.has_value()) << "GcChunk should still exist after failed GC";
  }

  // Restart the stopped EC server and wait for client routing info to refresh.
  ASSERT_OK(cluster_->restartStorage(ecIdx));
  ASSERT_TRUE(cluster_->waitStorageNodeStatus({*stopResult}));
  ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->nodeTargets(*stopResult)));
  std::this_thread::sleep_for(5_s);

  // scanAndGC again — should now process both GcChunks successfully.
  GcScanResult totalResult2;
  for (auto chainId : *chainIds) {
    auto result = folly::coro::blockingWait(gcClient.client->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
    ASSERT_OK(result);
    totalResult2.processed += result->processed;
    totalResult2.skipped += result->skipped;
    totalResult2.failed += result->failed;
  }
  ASSERT_EQ(totalResult2.processed, 2u) << "Both GcChunks should be processed after EC restart";
  ASSERT_EQ(totalResult2.failed, 0u);

  // Verify GcChunks are gone.
  for (auto *key : {&keyA, &keyB}) {
    auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, *key));
    ASSERT_OK(inspectResult);
    ASSERT_FALSE(inspectResult->gcInfo.has_value()) << "GcChunk should be removed after successful GC";
  }

  gcClient.client->stop();
  shortClient.client->stop();
}

// ============================================================================
// KvCacheMigrateTest — bidirectional EC layout migration (implicit ↔ per-blob).
// Uses a dedicated cluster with TWO EC chain tables: the implicit CrEcMapping
// points CR chains at the SOURCE table, while the per-blob target is a second,
// fully disjoint DEST table — so migration actually relocates (rather than
// skipping on identical/overlapping chains). The per-key target layout is the
// same deterministic gate the write path uses; tests pick the direction by the
// migrate client's key ratio (0.0 → implicit target, 1.0 → per-blob target).
// ============================================================================
class KvCacheMigrateTest : public KvCacheTestBase {
 protected:
  static void SetUpTestSuite() {
    ecData_ = 2;
    ecParity_ = 2;
    const uint32_t crServers = 2;
    const uint32_t ecServers = ecData_ + ecParity_;  // 1 target/chain → exactly k+m chains per EC table

    clusterConfig_.set_num_storage_servers(crServers + ecServers);
    clusterConfig_.set_num_disks_per_server(1);
    clusterConfig_.set_disable_meta(true);

    cluster_ = std::make_unique<Cluster>(clusterConfig_);
    ASSERT_OK(cluster_->start());
    ASSERT_TRUE(cluster_->waitStorageNodeStatus(cluster_->nodeIds())) << STACK_TRACE;

    crTableId_ = flat::ChainTableId(kChainTableId);         // CR
    ecSrcTableId_ = flat::ChainTableId(kChainTableId + 1);  // implicit source
    ecDstTableId_ = flat::ChainTableId(kChainTableId + 2);  // migration target

    // Both EC tables live on the same storage nodes but are separate chain tables → disjoint ChainIds
    // (a second target per disk), so migration relocates across them without extra servers.
    ASSERT_OK(cluster_->createTargetsAndChainTable(crTableId_, 2, 2, {0, (int32_t)crServers}));
    ASSERT_OK(cluster_->createTargetsAndChainTable(ecSrcTableId_,
                                                   1,
                                                   1,
                                                   {(int32_t)crServers, (int32_t)(crServers + ecServers)}));
    ASSERT_OK(cluster_->createTargetsAndChainTable(ecDstTableId_,
                                                   1,
                                                   1,
                                                   {(int32_t)crServers, (int32_t)(crServers + ecServers)}));
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds())) << STACK_TRACE;

    auto crChains = cluster_->chainIds(crTableId_);
    // Implicit mapping: CR chains → SOURCE EC table.
    ASSERT_OK(cluster_->createCrEcMapping(crTableId_, ecSrcTableId_, crChains.size(), ecData_, ecParity_));

    fsClient_ = cluster_->createFsClient();
    ASSERT_TRUE(fsClient_);
    auto mgmtdClient = fsClient_->mgmtd_client();

    kvConfig_ = KvCacheClientConfig();
    auto tc = makeMigrateTableConfig(/*ratio=*/0.0);
    setTableConfig(kvConfig_, kTestTable, tc);

    storageConfig_ = createStorageConfig();
    kvClient_ = std::make_unique<KvCacheClient>(kvConfig_, storageConfig_, *mgmtdClient);
    ASSERT_OK(kvClient_->start(folly::getGlobalCPUExecutor()));
  }

  static void TearDownTestSuite() { destroyCluster(kvClient_, fsClient_, cluster_); }

  // Build a table config for the migrate fixture. The deterministic two-level gate decides each blob's
  // target layout: root_ratio=1.0 (no root gate) + the given key ratio (0.0 → all implicit, 1.0 → all
  // per-blob). Group selection is DETERMINISTIC (random_group_id=false) so migrate is not rejected; a
  // large cr_group_size maps every CR chain to the single EC group. perBlobTable is the per-blob target
  // EC chain table (default ecDstTableId_; pass a different one to exercise group reconfiguration).
  static KvTableConfig makeMigrateTableConfig(double ratio,
                                              bool randomGroupId = false,
                                              bool randomModeSelect = false,
                                              flat::ChainTableId perBlobTable = flat::ChainTableId(0)) {
    KvTableConfig tc;
    tc.set_name(kTestTable);
    tc.set_chains_per_tree(4);
    tc.set_cr_chain_table_id(crTableId_);
    tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
    auto &pb = tc.per_blob_ec_group();
    pb.set_enabled(true);
    pb.set_chain_table_id(perBlobTable == flat::ChainTableId(0) ? ecDstTableId_ : perBlobTable);
    pb.set_chain_table_version(flat::ChainTableVersion(1));
    pb.set_data_fragments(ecData_);
    pb.set_parity_fragments(ecParity_);
    pb.set_root_ratio(1.0);
    pb.set_key_ratio(ratio);
    pb.set_random_group_id(randomGroupId);
    pb.set_random_mode_select(randomModeSelect);
    pb.set_cr_group_size(1000);  // all CR chains → the single EC group on the target table
    return tc;
  }

  // A fresh client whose per-table gate targets the given ratio (and optional testing switches / per-blob
  // target table), pointing at the same storage. Each call gives independent write contexts (fresh etags).
  // NOTE: KvCacheClient stores a REFERENCE to its config and registers a callback guard on it, so the
  // config must outlive the client. We keep these configs in a static deque (stable addresses, freed at
  // suite teardown) rather than on the stack — a local config would be destroyed on return, leaving the
  // client's guard dangling and crashing in stop()/dtor.
  static std::unique_ptr<KvCacheClient> makeClientWithRatio(double ratio,
                                                            bool randomGroupId = false,
                                                            bool randomModeSelect = false,
                                                            flat::ChainTableId perBlobTable = flat::ChainTableId(0)) {
    auto &cfg = ephemeralConfigs_.emplace_back();
    auto tc = makeMigrateTableConfig(ratio, randomGroupId, randomModeSelect, perBlobTable);
    setTableConfig(cfg, kTestTable, tc);
    auto client = std::make_unique<KvCacheClient>(cfg, storageConfig_, *fsClient_->mgmtd_client());
    auto started = client->start(folly::getGlobalCPUExecutor());
    EXPECT_TRUE(started) << (started ? "" : started.error().describe());
    return client;
  }

  // Write an implicit EC blob (kvClient_ has ratio 0 → implicit) and return its meta.
  static KvCacheBlobMeta writeImplicitEcBlob(const std::string &keyStr, std::vector<uint8_t> &data) {
    generateRandomData(data, 200 * 1024);  // > 64KB EC threshold
    auto totalBufSize = ecBufSize(data.size(), ecData_, ecParity_);
    std::vector<uint8_t> bufData(totalBufSize, 0);
    memcpy(bufData.data(), data.data(), data.size());
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());
    KvBlobUpdate update(KvBlobKey(keyStr, keyStr, 0), rdmaBuf, data.size());
    auto wr = folly::coro::blockingWait(kvClient_->write(kTestTable, {&update, 1}));
    EXPECT_EQ(wr.size(), 1u);
    EXPECT_TRUE(wr[0].hasValue());
    EXPECT_EQ(wr[0]->meta.storageType, StorageType::EC);
    EXPECT_TRUE(wr[0]->meta.ec_groups.empty()) << "write should be implicit (ec_groups empty)";
    return wr[0]->meta;
  }

  // Write a per-blob EC blob via a ratio=1.0 client (target per-blob) and return its meta.
  static KvCacheBlobMeta writePerBlobEcBlob(const std::string &keyStr, std::vector<uint8_t> &data) {
    auto perBlobClient = makeClientWithRatio(1.0);
    generateRandomData(data, 200 * 1024);  // > 64KB EC threshold
    auto totalBufSize = ecBufSize(data.size(), ecData_, ecParity_);
    std::vector<uint8_t> bufData(totalBufSize, 0);
    memcpy(bufData.data(), data.data(), data.size());
    auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());
    KvBlobUpdate update(KvBlobKey(keyStr, keyStr, 0), rdmaBuf, data.size());
    auto wr = folly::coro::blockingWait(perBlobClient->write(kTestTable, {&update, 1}));
    EXPECT_EQ(wr.size(), 1u);
    EXPECT_TRUE(wr[0].hasValue());
    EXPECT_EQ(wr[0]->meta.storageType, StorageType::EC);
    EXPECT_FALSE(wr[0]->meta.ec_groups.empty()) << "write should be per-blob (ec_groups non-empty)";
    auto meta = wr[0]->meta;
    perBlobClient->stop();
    return meta;
  }

  static void readAndVerify(const std::string &keyStr, const std::vector<uint8_t> &expected) {
    auto totalBufSize = ecBufSize(expected.size(), ecData_, ecParity_);
    std::vector<uint8_t> readBufData(totalBufSize, 0);
    auto readBuf = net::RDMABuf::createFromUserBuffer(readBufData.data(), readBufData.size());
    KvBlobReadReq readReq(KvBlobKey(keyStr, keyStr, 0), readBuf);
    auto rr = folly::coro::blockingWait(kvClient_->read(kTestTable, {&readReq, 1}, false));
    ASSERT_EQ(rr.size(), 1u);
    ASSERT_OK(rr[0]);
    auto &rsp = **rr[0];
    ASSERT_EQ(rsp.dataLength, expected.size());
    ASSERT_EQ(memcmp(readBufData.data(), expected.data(), expected.size()), 0);
  }

  // Run migrate for a single key with a caller-provided scratch buffer (migrate no longer allocates
  // internally). Sized for the EC layout — src/dst tables share ecData_/ecParity_, so one ecBufSize
  // covers both the old-read and new-encode layouts. blockingWait keeps bufData alive for the call.
  static std::vector<Result<KvMigrateRsp>> migrateOne(KvCacheClient &client, const KvBlobKey &key, size_t dataSize) {
    std::vector<uint8_t> bufData(ecBufSize(dataSize, ecData_, ecParity_), 0);
    auto buf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());
    KvBlobMigrateReq req(key, buf);
    return folly::coro::blockingWait(client.migrate(kTestTable, {&req, 1}));
  }

  static ClusterConfig clusterConfig_;
  static std::unique_ptr<Cluster> cluster_;
  static flat::ChainTableId crTableId_;
  static flat::ChainTableId ecSrcTableId_;
  static flat::ChainTableId ecDstTableId_;
  static std::shared_ptr<client::fs::Client> fsClient_;
  static std::unique_ptr<KvCacheClient> kvClient_;
  static KvCacheClientConfig kvConfig_;
  static StorageClient::Config storageConfig_;
  // Configs for ephemeral clients built by makeClientWithRatio — must outlive those clients (the
  // client holds a reference + callback guard). std::deque keeps element addresses stable across pushes.
  static std::deque<KvCacheClientConfig> ephemeralConfigs_;
  static uint32_t ecData_;
  static uint32_t ecParity_;
};

ClusterConfig KvCacheMigrateTest::clusterConfig_;
std::unique_ptr<Cluster> KvCacheMigrateTest::cluster_;
flat::ChainTableId KvCacheMigrateTest::crTableId_;
flat::ChainTableId KvCacheMigrateTest::ecSrcTableId_;
flat::ChainTableId KvCacheMigrateTest::ecDstTableId_;
std::shared_ptr<client::fs::Client> KvCacheMigrateTest::fsClient_;
std::unique_ptr<KvCacheClient> KvCacheMigrateTest::kvClient_;
KvCacheClientConfig KvCacheMigrateTest::kvConfig_;
StorageClient::Config KvCacheMigrateTest::storageConfig_;
std::deque<KvCacheClientConfig> KvCacheMigrateTest::ephemeralConfigs_;
uint32_t KvCacheMigrateTest::ecData_;
uint32_t KvCacheMigrateTest::ecParity_;

// Implicit EC blob → per-blob group on a disjoint EC table. Data stays readable; etag changes.
// Target is per-blob because the migrate client's gate is ratio=1.0.
TEST_F(KvCacheMigrateTest, MigrateImplicitToPerBlob) {
  const std::string keyStr = "migrate-implicit";
  std::vector<uint8_t> data;
  auto srcMeta = writeImplicitEcBlob(keyStr, data);
  ASSERT_FALSE(srcMeta.etag.empty());

  // Sanity: readable before migration.
  readAndVerify(keyStr, data);

  auto mc = makeClientWithRatio(1.0);  // target per-blob
  KvBlobKey key(keyStr, keyStr, 0);
  auto mr = migrateOne(*mc, key, data.size());
  ASSERT_EQ(mr.size(), 1u);
  ASSERT_OK(mr[0]);
  EXPECT_EQ(mr[0]->outcome, KvMigrateRsp::Outcome::kMigrated);
  ASSERT_TRUE(mr[0]->meta.has_value());
  auto &newMeta = *mr[0]->meta;
  ASSERT_FALSE(newMeta.ec_groups.empty()) << "migrated blob must be per-blob";
  EXPECT_EQ(newMeta.ec_groups[0].ecChainTable.value, ecDstTableId_.toUnderType())
      << "fragments must point at the destination EC table";
  EXPECT_NE(newMeta.etag, srcMeta.etag) << "migration mints a new etag";

  // Still readable after migration, same data; meta is now per-blob.
  readAndVerify(keyStr, data);

  auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, key));
  ASSERT_OK(inspectResult);
  ASSERT_TRUE(inspectResult->meta.has_value());
  EXPECT_FALSE(inspectResult->meta->ec_groups.empty());
  EXPECT_EQ(inspectResult->meta->etag, newMeta.etag);
  mc->stop();
}

// Per-blob EC blob → back to implicit. Reverse migration: data stays readable; etag changes; the
// committed meta is implicit (ec_groups empty). Target is implicit because the migrate client's
// gate is ratio=0.0.
TEST_F(KvCacheMigrateTest, MigratePerBlobToImplicit) {
  const std::string keyStr = "migrate-reverse";
  std::vector<uint8_t> data;
  auto srcMeta = writePerBlobEcBlob(keyStr, data);
  ASSERT_FALSE(srcMeta.etag.empty());
  ASSERT_FALSE(srcMeta.ec_groups.empty());

  readAndVerify(keyStr, data);

  auto mc = makeClientWithRatio(0.0);  // target implicit
  KvBlobKey key(keyStr, keyStr, 0);
  auto mr = migrateOne(*mc, key, data.size());
  ASSERT_EQ(mr.size(), 1u);
  ASSERT_OK(mr[0]);
  EXPECT_EQ(mr[0]->outcome, KvMigrateRsp::Outcome::kMigrated);
  ASSERT_TRUE(mr[0]->meta.has_value());
  auto &newMeta = *mr[0]->meta;
  EXPECT_TRUE(newMeta.ec_groups.empty()) << "migrated blob must be implicit";
  EXPECT_NE(newMeta.etag, srcMeta.etag) << "migration mints a new etag";

  readAndVerify(keyStr, data);

  auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, key));
  ASSERT_OK(inspectResult);
  ASSERT_TRUE(inspectResult->meta.has_value());
  EXPECT_TRUE(inspectResult->meta->ec_groups.empty());
  EXPECT_EQ(inspectResult->meta->etag, newMeta.etag);
  mc->stop();
}

// Migrating a non-existent key is a no-op skip (not an error).
TEST_F(KvCacheMigrateTest, MigrateNonExistentSkips) {
  auto mc = makeClientWithRatio(1.0);
  KvBlobKey key("migrate-missing", "migrate-missing", 0);
  auto mr = migrateOne(*mc, key, 200 * 1024);
  ASSERT_EQ(mr.size(), 1u);
  ASSERT_OK(mr[0]);
  EXPECT_EQ(mr[0]->outcome, KvMigrateRsp::Outcome::kSkippedNotEc);
  mc->stop();
}

// A blob already on the expected group skips with kSkippedIdentical (current chains == target chains):
// per-blob target on a per-blob blob already on that group, and implicit target on an implicit blob.
TEST_F(KvCacheMigrateTest, MigrateAlreadyAtTargetSkips) {
  const std::string keyStr = "migrate-twice";
  std::vector<uint8_t> data;
  writeImplicitEcBlob(keyStr, data);

  KvBlobKey key(keyStr, keyStr, 0);

  // Implicit blob, implicit target → current chains (mapping) == expected chains → identical.
  {
    auto mc = makeClientWithRatio(0.0);
    auto r = migrateOne(*mc, key, data.size());
    ASSERT_EQ(r.size(), 1u);
    ASSERT_OK(r[0]);
    EXPECT_EQ(r[0]->outcome, KvMigrateRsp::Outcome::kSkippedIdentical);
    mc->stop();
  }

  // Migrate forward to per-blob.
  {
    auto mc = makeClientWithRatio(1.0);
    auto first = migrateOne(*mc, key, data.size());
    ASSERT_EQ(first.size(), 1u);
    ASSERT_OK(first[0]);
    EXPECT_EQ(first[0]->outcome, KvMigrateRsp::Outcome::kMigrated);
    mc->stop();
  }

  // Per-blob blob, same per-blob target (fresh client ctx → new etag) → already on the expected group.
  {
    auto mc = makeClientWithRatio(1.0);
    auto second = migrateOne(*mc, key, data.size());
    ASSERT_EQ(second.size(), 1u);
    ASSERT_OK(second[0]);
    EXPECT_EQ(second[0]->outcome, KvMigrateRsp::Outcome::kSkippedIdentical);
    mc->stop();
  }

  readAndVerify(keyStr, data);
}

// A per-blob blob on a STALE group must relocate even though it is already per-blob: the expected
// per-blob group's chain table changed. Here the blob is written per-blob on ecDstTableId_, then the
// migrate client's per_blob target points at a DIFFERENT EC table (ecSrcTableId_) → disjoint chains →
// the blob is migrated to the new expected group rather than skipped.
TEST_F(KvCacheMigrateTest, MigratePerBlobToReconfiguredGroup) {
  const std::string keyStr = "migrate-stale-group";
  std::vector<uint8_t> data;
  auto srcMeta = writePerBlobEcBlob(keyStr, data);  // per-blob on ecDstTableId_
  ASSERT_FALSE(srcMeta.ec_groups.empty());
  EXPECT_EQ(srcMeta.ec_groups[0].ecChainTable.value, ecDstTableId_.toUnderType());

  // Target group reconfigured to ecSrcTableId_ (disjoint from ecDstTableId_).
  auto mc = makeClientWithRatio(1.0, /*randomGroupId=*/false, /*randomModeSelect=*/false, ecSrcTableId_);
  KvBlobKey key(keyStr, keyStr, 0);
  auto mr = migrateOne(*mc, key, data.size());
  ASSERT_EQ(mr.size(), 1u);
  ASSERT_OK(mr[0]);
  EXPECT_EQ(mr[0]->outcome, KvMigrateRsp::Outcome::kMigrated) << "stale per-blob group must relocate";
  ASSERT_TRUE(mr[0]->meta.has_value());
  auto &newMeta = *mr[0]->meta;
  ASSERT_FALSE(newMeta.ec_groups.empty());
  EXPECT_EQ(newMeta.ec_groups[0].ecChainTable.value, ecSrcTableId_.toUnderType())
      << "fragments must now point at the reconfigured EC table";
  EXPECT_NE(newMeta.etag, srcMeta.etag);

  readAndVerify(keyStr, data);
  mc->stop();
}

// Testing-only non-determinism switches make a stable per-key target impossible → migrate is rejected.
TEST_F(KvCacheMigrateTest, MigrateRejectsNonDeterministicSwitches) {
  const std::string keyStr = "migrate-reject";
  std::vector<uint8_t> data;
  writeImplicitEcBlob(keyStr, data);
  KvBlobKey key(keyStr, keyStr, 0);

  for (bool randomGroupId : {true, false}) {
    bool randomModeSelect = !randomGroupId;  // exercise one switch on at a time
    auto mc = makeClientWithRatio(1.0, randomGroupId, randomModeSelect);
    auto mr = migrateOne(*mc, key, data.size());
    ASSERT_EQ(mr.size(), 1u);
    ASSERT_FALSE(mr[0]) << "migrate must be rejected with non-determinism switches on";
    EXPECT_EQ(mr[0].error().code(), StorageClientCode::kInvalidArg);
    mc->stop();
  }
}

// Migration commit leaves a residual GcChunk recording ONLY the old implicit fragments (E_old) for
// cleanup; the new per-blob group is already live in meta. A GC sweep reclaims that residual without
// touching the live new group. (The new group itself is tracked by an in-progress GcChunk DURING the
// write — the path that previously leaked when commit was preempted or the process crashed.)
TEST_F(KvCacheMigrateTest, MigrateResidualGcReclaimed) {
  const std::string keyStr = "migrate-gc-residual";
  std::vector<uint8_t> data;
  writeImplicitEcBlob(keyStr, data);

  auto mc = makeClientWithRatio(1.0);
  KvBlobKey key(keyStr, keyStr, 0);
  auto mr = migrateOne(*mc, key, data.size());
  ASSERT_EQ(mr.size(), 1u);
  ASSERT_OK(mr[0]);
  EXPECT_EQ(mr[0]->outcome, KvMigrateRsp::Outcome::kMigrated);
  mc->stop();

  // Sweep all CR chains to reclaim any residual GcChunk the commit left (migration also attempts an
  // inline best-effort cleanup, so this is idempotent — it may find nothing).
  auto crChains = kvClient_->getAllCRChainIds(kTestTable);
  ASSERT_OK(crChains);
  for (auto chainId : *crChains) {
    for (int i = 0; i < 8; i++) {
      auto result = folly::coro::blockingWait(kvClient_->scanAndGC(kTestTable, chainId, std::nullopt, 100, 0));
      ASSERT_OK(result);
      if (!result->nextCursor.has_value()) break;
    }
  }

  // Residual GcChunk is gone; the blob still reads — the old-fragment cleanup never touched the live
  // new per-blob group (disjoint chains).
  auto inspectResult = folly::coro::blockingWait(kvClient_->inspect(kTestTable, key));
  ASSERT_OK(inspectResult);
  ASSERT_TRUE(inspectResult->meta.has_value());
  EXPECT_FALSE(inspectResult->meta->ec_groups.empty()) << "still per-blob after GC";
  EXPECT_FALSE(inspectResult->gcInfo.has_value()) << "residual GcChunk reclaimed";
  readAndVerify(keyStr, data);
}

// ============================================================================
// PerBlobEcDeterministicTest — directly exercises allocatePerBlobEcGroup in its
// DEFAULT deterministic mode (random_group_id=false). The other per-blob tests run
// with random_group_id=true (enablePerBlobEc), so the production-default mapping
// groupIdx = crChainIdx / cr_group_size would otherwise be untested. Uses an EC
// chain table wide enough for several groups so the division is observable.
// ============================================================================
class PerBlobEcDeterministicTest : public KvCacheTestBase {
 protected:
  static void SetUpTestSuite() {
    ecData_ = 2;
    ecParity_ = 2;  // k+m = 4
    const uint32_t crServers = 2;
    const uint32_t ecServers = ecData_ + ecParity_;  // 4

    clusterConfig_.set_num_storage_servers(crServers + ecServers);
    clusterConfig_.set_num_disks_per_server(1);
    clusterConfig_.set_disable_meta(true);

    cluster_ = std::make_unique<Cluster>(clusterConfig_);
    ASSERT_OK(cluster_->start());
    ASSERT_TRUE(cluster_->waitStorageNodeStatus(cluster_->nodeIds())) << STACK_TRACE;

    crTableId_ = flat::ChainTableId(kChainTableId);
    ecTableId_ = flat::ChainTableId(kChainTableId + 1);

    // 2 servers * 1 disk * 3 targets/disk / 2 targets/chain = 3 CR chains → 3 CR groups
    // (crGroupSize=1), matching the 3 EC groups below (server requires #CR groups == #EC groups).
    ASSERT_OK(cluster_->createTargetsAndChainTable(crTableId_, 3, 2, {0, (int32_t)crServers}));
    // 4 servers * 1 disk * 3 targets/disk / 1 target/chain = 12 EC chains → 12 / (k+m=4) = 3 groups.
    ASSERT_OK(
        cluster_->createTargetsAndChainTable(ecTableId_, 3, 1, {(int32_t)crServers, (int32_t)(crServers + ecServers)}));
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds())) << STACK_TRACE;

    auto crChains = cluster_->chainIds(crTableId_);
    ASSERT_EQ(crChains.size(), kNumGroups) << "expected one CR chain per group";
    ASSERT_OK(cluster_->createCrEcMapping(crTableId_, ecTableId_, crChains.size() / kNumGroups, ecData_, ecParity_));

    fsClient_ = cluster_->createFsClient();
    ASSERT_TRUE(fsClient_);
    auto mgmtdClient = fsClient_->mgmtd_client();

    kvConfig_ = KvCacheClientConfig();
    KvTableConfig tc;
    tc.set_name(kTestTable);
    tc.set_chains_per_tree(4);
    tc.set_cr_chain_table_id(crTableId_);
    tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
    {
      auto &pb = tc.per_blob_ec_group();
      pb.set_enabled(true);
      pb.set_chain_table_id(ecTableId_);
      pb.set_chain_table_version(flat::ChainTableVersion(1));
      pb.set_data_fragments(ecData_);
      pb.set_parity_fragments(ecParity_);
      pb.set_key_ratio(1.0);
      pb.set_random_group_id(false);  // DETERMINISTIC — the path under test
      pb.set_cr_group_size(kCrGroupSize);
    }
    setTableConfig(kvConfig_, kTestTable, tc);

    storageConfig_ = createStorageConfig();
    kvClient_ = std::make_unique<KvCacheClient>(kvConfig_, storageConfig_, *mgmtdClient);
    ASSERT_OK(kvClient_->start(folly::getGlobalCPUExecutor()));
  }

  static void TearDownTestSuite() { destroyCluster(kvClient_, fsClient_, cluster_); }

  static constexpr uint32_t kCrGroupSize = 4;
  static constexpr uint32_t kNumGroups = 3;  // 12 EC chains / (k+m=4)

  static ClusterConfig clusterConfig_;
  static std::unique_ptr<Cluster> cluster_;
  static flat::ChainTableId crTableId_;
  static flat::ChainTableId ecTableId_;
  static std::shared_ptr<client::fs::Client> fsClient_;
  static std::unique_ptr<KvCacheClient> kvClient_;
  static KvCacheClientConfig kvConfig_;
  static StorageClient::Config storageConfig_;
  static uint32_t ecData_;
  static uint32_t ecParity_;
};

ClusterConfig PerBlobEcDeterministicTest::clusterConfig_;
std::unique_ptr<Cluster> PerBlobEcDeterministicTest::cluster_;
flat::ChainTableId PerBlobEcDeterministicTest::crTableId_;
flat::ChainTableId PerBlobEcDeterministicTest::ecTableId_;
std::shared_ptr<client::fs::Client> PerBlobEcDeterministicTest::fsClient_;
std::unique_ptr<KvCacheClient> PerBlobEcDeterministicTest::kvClient_;
KvCacheClientConfig PerBlobEcDeterministicTest::kvConfig_;
StorageClient::Config PerBlobEcDeterministicTest::storageConfig_;
uint32_t PerBlobEcDeterministicTest::ecData_;
uint32_t PerBlobEcDeterministicTest::ecParity_;

// groupIdx = crChainIdx / cr_group_size, stable across calls, valid while groupIdx < numGroups.
TEST_F(PerBlobEcDeterministicTest, GroupIdFollowsCrChainIndex) {
  auto cfg = kvClient_->getTableConfig(kTestTable);
  ASSERT_OK(cfg);
  const auto &config = **cfg;
  ASSERT_TRUE(config.per_blob_ec_group.has_value());
  ASSERT_FALSE(config.per_blob_ec_group->random_group_id);

  // Every CR chain index in [0, kNumGroups * kCrGroupSize) maps to crChainIdx / kCrGroupSize,
  // and the result is independent of ecOffsetSeed.
  for (uint32_t crChainIdx = 0; crChainIdx < kNumGroups * kCrGroupSize; ++crChainIdx) {
    auto g = kvClient_->allocatePerBlobEcGroupForTest(config, crChainIdx, /*ecOffsetSeed=*/crChainIdx * 7 + 1);
    ASSERT_OK(g) << "crChainIdx=" << crChainIdx;
    EXPECT_EQ(g->ecGroupId.value, crChainIdx / kCrGroupSize) << "crChainIdx=" << crChainIdx;
    EXPECT_EQ(g->ecChainTable.value, ecTableId_.toUnderType());
    EXPECT_EQ(g->ecDataFragments, ecData_);
    EXPECT_EQ(g->ecParityFragments, ecParity_);

    // Deterministic: same crChainIdx → same group, regardless of seed.
    auto again = kvClient_->allocatePerBlobEcGroupForTest(config, crChainIdx, /*ecOffsetSeed=*/0);
    ASSERT_OK(again);
    EXPECT_EQ(again->ecGroupId.value, g->ecGroupId.value);
  }
}

// groupIdx == numGroups (and beyond) overflows the EC table → kRoutingError, never a silent wrap.
TEST_F(PerBlobEcDeterministicTest, OutOfRangeCrChainIndexFails) {
  auto cfg = kvClient_->getTableConfig(kTestTable);
  ASSERT_OK(cfg);
  const auto &config = **cfg;

  // First crChainIdx whose group index == kNumGroups.
  auto firstOob = kvClient_->allocatePerBlobEcGroupForTest(config, kNumGroups * kCrGroupSize, 0);
  ASSERT_FALSE(firstOob) << "groupIdx == numGroups must be rejected";
  EXPECT_EQ(firstOob.error().code(), StorageClientCode::kRoutingError);

  auto wayOob = kvClient_->allocatePerBlobEcGroupForTest(config, 10000, 0);
  ASSERT_FALSE(wayOob);
}

TEST_F(PerBlobEcDeterministicTest, SpreadNewWritesKeepExistingDataReadable) {
  KvCacheClientConfig cfg;
  KvTableConfig tc = kvConfig_.table_configs().front();
  tc.set_chain_mapper("hash_v3");
  tc.set_chains_per_tree(1);
  auto &pb = tc.per_blob_ec_group();
  pb.set_cr_group_size(1);
  pb.set_key_ratio(0.0);  // Start with an existing implicit blob.
  setTableConfig(cfg, kTestTable, tc);
  auto retained = tc;
  retained.set_name("retained");
  ASSERT_TRUE(cfg.set_table_configs({tc, retained}));
  auto storageCfg = createStorageConfig();
  KvCacheClient client(cfg, storageCfg, *fsClient_->mgmtd_client());
  ASSERT_OK(client.start(folly::getGlobalCPUExecutor()));
  auto stop = folly::makeGuard([&] { client.stop(); });
  auto hotUpdateTableConfig = [&] {
    toml::table updates;
    updates.insert("table_configs",
                   pb.ec_spread_factor() == 2 ? toml::array{tc.toToml()} : toml::array{tc.toToml(), retained.toToml()});
    const auto text = config::tomlToString(updates);
    return cfg.atomicallyUpdate(std::string_view(text), /*isHotUpdate=*/true);
  };

  std::vector<uint8_t> data(70 * 1024, 0x5a);
  std::vector<uint8_t> buffer(ecBufSize(data.size(), ecData_, ecParity_));
  auto rdma = net::RDMABuf::createFromUserBuffer(buffer.data(), buffer.size());
  std::vector<KvBlobKey> keys;
  std::set<uint32_t> groups;
  for (uint32_t i = 0; i < 25; i++) {
    if (i == 1) {
      pb.set_key_ratio(1.0);
      pb.set_ec_spread_factor(3);
      ASSERT_OK(hotUpdateTableConfig());
      auto resolved = client.getTableConfig(kTestTable);
      ASSERT_OK(resolved);
      ASSERT_EQ((*resolved)->per_blob_ec_group->ec_spread_factor, 3u);
    }
    keys.emplace_back(fmt::format("ec-spread-{}", i), "ec-spread-root", 1);
    memcpy(buffer.data(), data.data(), data.size());
    KvBlobUpdate update(keys.back(), rdma, data.size());
    auto result = folly::coro::blockingWait(client.write(kTestTable, {&update, 1}));
    ASSERT_EQ(result.size(), 1u);
    ASSERT_OK(result[0]);
    if (i == 0) {
      auto retainedWrite = folly::coro::blockingWait(client.write("retained", {&update, 1}));
      ASSERT_OK(retainedWrite[0]);
    }
    if (i == 0) {
      EXPECT_TRUE(result[0]->meta.ec_groups.empty());
    } else {
      ASSERT_EQ(result[0]->meta.ec_groups.size(), 1u);
      groups.insert(result[0]->meta.ec_groups[0].ecGroupId.value);
    }
  }
  EXPECT_EQ(groups, (std::set<uint32_t>{0, 1, 2}));

  // DFATAL aborts debug builds; debug rejection is covered by EcSpreadConfigTest death tests.
  if constexpr (!folly::kIsDebug) {
    // Routing-dependent invalid hot update: 3 partitions cannot form pools of 2.
    auto before = client.getEffectiveConfig();
    pb.set_ec_spread_factor(2);
    ASSERT_OK(hotUpdateTableConfig());
    auto previous = client.getTableConfig(kTestTable);
    ASSERT_OK(previous);
    EXPECT_EQ((*previous)->per_blob_ec_group->ec_spread_factor, 3u);
    ASSERT_OK(client.getTableConfig("retained"));
    // The removed-but-rejected table must stay excluded from unknown-table scans,
    // which feed match_undefined_tables GC rules.
    auto scanChains = client.getAllCRChainIds("retained");
    ASSERT_OK(scanChains);
    for (auto chain : *scanChains) {
      std::optional<ListCursor> cursor;
      do {
        auto page = folly::coro::blockingWait(client.listUnknownTableBlobs(chain, cursor));
        ASSERT_OK(page);
        for (const auto &blob : page->blobs) EXPECT_NE(blob.tableName, "retained");
        cursor = page->nextCursor;
      } while (cursor);
    }
    ASSERT_OK(cfg.atomicallyUpdate(std::string_view("per_blob_ec_rollback = true")));
    EXPECT_EQ(client.getEffectiveConfig(), before);
    EXPECT_TRUE((*client.getTableConfig(kTestTable))->per_blob_ec_group);
    ASSERT_OK(client.getTableConfig("retained"));
    ASSERT_OK(cfg.atomicallyUpdate(std::string_view("per_blob_ec_rollback = false")));
  }

  // Changing F only affects future allocation; both implicit and spread blobs remain readable.
  pb.set_ec_spread_factor(1);
  ASSERT_OK(hotUpdateTableConfig());
  auto restored = client.getTableConfig(kTestTable);
  ASSERT_OK(restored);
  ASSERT_EQ((*restored)->per_blob_ec_group->ec_spread_factor, 1u);
  for (auto &key : keys) {
    std::fill(buffer.begin(), buffer.end(), 0);
    KvBlobReadReq request(key, rdma);
    auto result = folly::coro::blockingWait(client.read(kTestTable, {&request, 1}, false));
    ASSERT_EQ(result.size(), 1u);
    ASSERT_OK(result[0]);
    ASSERT_TRUE(result[0]->has_value());
    EXPECT_EQ((**result[0]).dataLength, data.size());
    EXPECT_EQ(memcmp(buffer.data(), data.data(), data.size()), 0);
  }
}

TEST_F(PerBlobEcDeterministicTest, RejectSpreadRoutingLayoutOnStart) {
  for (uint32_t stripe : {1u, 2u}) {
    KvCacheClientConfig cfg;
    KvTableConfig tc = kvConfig_.table_configs().front();
    tc.set_chain_mapper("hash_v3");
    tc.set_chains_per_tree(stripe);
    tc.per_blob_ec_group().set_cr_group_size(1);
    tc.per_blob_ec_group().set_ec_spread_factor(2);
    setTableConfig(cfg, kTestTable, tc);
    auto storageCfg = createStorageConfig();
    KvCacheClient client(cfg, storageCfg, *fsClient_->mgmtd_client());
    auto result = client.start(folly::getGlobalCPUExecutor());
    auto stop = folly::makeGuard([&] { client.stop(); });
    ASSERT_FALSE(result) << "stripe=" << stripe;
    EXPECT_EQ(result.error().code(), StorageClientCode::kInvalidArg);
  }
}

// ============================================================================
// KvCacheOldClientCompatTest — old-client compatibility of the per-blob EC feature
//
// The shell test tests/kvcache/per_blob_ec_upgrade_test.sh validates upgrade
// compatibility by running an OLD admin_cli (no per-blob code) against a NEW one.
// A unit test cannot spawn an old binary, so instead it asserts the structural
// invariants in `meta` and `gcInfo` that DEFINE old-client compatibility:
//
//   An old client only understands CR and IMPLICIT EC — storageType==EC with an
//   EMPTY ec_groups, whose fragments are located via the global CrEcMapping. It
//   does NOT understand meta.ec_groups; a non-empty ec_groups would make it route
//   to the wrong EC chains (mis-read, or delete the live MetaChunk as
//   "unrecoverable"). So "an old client can safely handle this blob" reduces to
//   "meta.ec_groups is empty", and "an old-style GC can clean it" reduces to the
//   implicit GcInfo form (implicitCleanable, implicitEtag==meta.etag).
//
// Two clients share one cluster: `implicitClient_` (per_blob_ec_group disabled →
// every EC write is implicit) and `perBlobClient_` (enabled, ratio=1.0 → every EC
// write is per-blob). Both use overwrite_existing_after=0s so overwrites apply
// immediately without sleeping. The tests mirror the shell phases:
//   - ForwardCompat  (Phase 2): implicit write → ec_groups empty (old can read).
//   - PerBlobWrite   (Phase 3): per-blob write → ec_groups populated (old must NOT touch).
//   - RollbackToImplicit (Phase 5): per-blob then implicit-overwrite → ec_groups
//     cleared back to implicit (old can read again), old per-blob fragments tracked
//     for cleanup so nothing leaks.
//   - ImplicitRemoveGc (Phase 4): implicit write → remove → implicit GcInfo form
//     (the cleanup path an old client uses).
// ============================================================================

class KvCacheOldClientCompatTest : public KvCacheTestBase {
 protected:
  static void SetUpTestSuite() {
    crServers_ = 2;
    ecData_ = 2;
    ecParity_ = 2;
    ecServers_ = ecData_ + ecParity_;

    // Reuse the shared cluster setup (targets, chain tables, CrEcMapping, fsClient). It also
    // builds a throwaway kvClient we don't use — stop it so it doesn't hold resources.
    initCluster(clusterConfig_,
                cluster_,
                crTableId_,
                ecTableId_,
                crChains_,
                ecChains_,
                fsClient_,
                scratchClient_,
                scratchConfig_,
                scratchStorage_,
                crServers_,
                ecData_,
                ecParity_,
                ecServers_);
    if (scratchClient_) scratchClient_->stop();
    scratchClient_.reset();

    implicitClient_ = makeClient(implicitConfig_, implicitStorage_, /*perBlob=*/false);
    perBlobClient_ = makeClient(perBlobConfig_, perBlobStorage_, /*perBlob=*/true);
  }

  static void TearDownTestSuite() {
    if (implicitClient_) implicitClient_->stop();
    implicitClient_.reset();
    if (perBlobClient_) perBlobClient_->stop();
    perBlobClient_.reset();
    destroyCluster(scratchClient_, fsClient_, cluster_);
  }

  // Build a client whose per_blob_ec_group is either disabled (implicit-only) or enabled at
  // ratio=1.0 (per-blob always). overwrite_existing_after=0s makes overwrites immediate.
  static std::unique_ptr<KvCacheClient> makeClient(KvCacheClientConfig &cfg, StorageClient::Config &sc, bool perBlob) {
    cfg = KvCacheClientConfig();
    cfg.set_overwrite_existing_after(0_s);
    KvTableConfig tc;
    tc.set_name(kTestTable);
    tc.set_chains_per_tree(4);
    tc.set_cr_chain_table_id(crTableId_);
    tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
    tc.set_overwrite_existing_after(std::optional<Duration>(0_s));
    if (perBlob) {
      auto &pb = tc.per_blob_ec_group();
      pb.set_enabled(true);
      pb.set_chain_table_id(ecTableId_);
      pb.set_chain_table_version(flat::ChainTableVersion(1));
      pb.set_data_fragments(ecData_);
      pb.set_parity_fragments(ecParity_);
      pb.set_key_ratio(1.0);         // every eligible key → per-blob
      pb.set_random_group_id(true);  // group choice irrelevant to compatibility, only ec_groups non-emptiness
    }
    // perBlob=false → leave per_blob_ec_group at its default (enabled=false): implicit-only.
    setTableConfig(cfg, kTestTable, tc);
    sc = createStorageConfig();
    auto c = std::make_unique<KvCacheClient>(cfg, sc, *fsClient_->mgmtd_client());
    EXPECT_TRUE(c->start(folly::getGlobalCPUExecutor()));
    return c;
  }

  static ClusterConfig clusterConfig_;
  static std::unique_ptr<Cluster> cluster_;
  static flat::ChainTableId crTableId_;
  static flat::ChainTableId ecTableId_;
  static std::vector<flat::ChainId> crChains_;
  static std::vector<flat::ChainId> ecChains_;
  static std::shared_ptr<client::fs::Client> fsClient_;
  static std::unique_ptr<KvCacheClient> implicitClient_;
  static std::unique_ptr<KvCacheClient> perBlobClient_;
  static KvCacheClientConfig implicitConfig_;
  static KvCacheClientConfig perBlobConfig_;
  static StorageClient::Config implicitStorage_;
  static StorageClient::Config perBlobStorage_;
  // Throwaway client built by initCluster (unused).
  static std::unique_ptr<KvCacheClient> scratchClient_;
  static KvCacheClientConfig scratchConfig_;
  static StorageClient::Config scratchStorage_;
  static uint32_t crServers_;
  static uint32_t ecData_;
  static uint32_t ecParity_;
  static uint32_t ecServers_;
};

ClusterConfig KvCacheOldClientCompatTest::clusterConfig_;
std::unique_ptr<Cluster> KvCacheOldClientCompatTest::cluster_;
flat::ChainTableId KvCacheOldClientCompatTest::crTableId_;
flat::ChainTableId KvCacheOldClientCompatTest::ecTableId_;
std::vector<flat::ChainId> KvCacheOldClientCompatTest::crChains_;
std::vector<flat::ChainId> KvCacheOldClientCompatTest::ecChains_;
std::shared_ptr<client::fs::Client> KvCacheOldClientCompatTest::fsClient_;
std::unique_ptr<KvCacheClient> KvCacheOldClientCompatTest::implicitClient_;
std::unique_ptr<KvCacheClient> KvCacheOldClientCompatTest::perBlobClient_;
KvCacheClientConfig KvCacheOldClientCompatTest::implicitConfig_;
KvCacheClientConfig KvCacheOldClientCompatTest::perBlobConfig_;
StorageClient::Config KvCacheOldClientCompatTest::implicitStorage_;
StorageClient::Config KvCacheOldClientCompatTest::perBlobStorage_;
std::unique_ptr<KvCacheClient> KvCacheOldClientCompatTest::scratchClient_;
KvCacheClientConfig KvCacheOldClientCompatTest::scratchConfig_;
StorageClient::Config KvCacheOldClientCompatTest::scratchStorage_;
uint32_t KvCacheOldClientCompatTest::crServers_;
uint32_t KvCacheOldClientCompatTest::ecData_;
uint32_t KvCacheOldClientCompatTest::ecParity_;
uint32_t KvCacheOldClientCompatTest::ecServers_;

// Phase 2 — forward compat. A new client with per-blob DISABLED writes EC the old way:
// meta.ec_groups must be empty, so an old client locates the fragments via CrEcMapping.
TEST_F(KvCacheOldClientCompatTest, ForwardCompat_ImplicitWriteHasNoEcGroups) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), ecData_, ecParity_);
  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobKey key("compat-impl-write", "compat-impl-write", 0);
  KvBlobUpdate update(key, rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(implicitClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);
  ASSERT_EQ(wr[0]->meta.storageType, StorageType::EC);
  ASSERT_TRUE(wr[0]->meta.ec_groups.empty()) << "implicit write must not record explicit ec_groups";

  // Inspect the persisted MetaChunk — this is what an old client would deserialize.
  auto ins = folly::coro::blockingWait(implicitClient_->inspect(kTestTable, key));
  ASSERT_OK(ins);
  ASSERT_TRUE(ins->meta.has_value());
  ASSERT_EQ(ins->meta->storageType, StorageType::EC);
  ASSERT_TRUE(ins->meta->ec_groups.empty())
      << "implicit EC blob carries no ec_groups → old client reads it via CrEcMapping";
}

// Phase 3 — a per-blob write records explicit ec_groups. This is the blob an old client must
// NEVER touch (it cannot interpret ec_groups). Assert the group is self-describing and points
// at the per-blob EC chain table with the configured k/m.
TEST_F(KvCacheOldClientCompatTest, PerBlobWriteRecordsExplicitGroups) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), ecData_, ecParity_);
  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobKey key("compat-perblob-write", "compat-perblob-write", 0);
  KvBlobUpdate update(key, rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(perBlobClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);
  ASSERT_EQ(wr[0]->meta.storageType, StorageType::EC);

  auto ins = folly::coro::blockingWait(perBlobClient_->inspect(kTestTable, key));
  ASSERT_OK(ins);
  ASSERT_TRUE(ins->meta.has_value());
  ASSERT_EQ(ins->meta->storageType, StorageType::EC);
  ASSERT_FALSE(ins->meta->ec_groups.empty()) << "per-blob write must record explicit ec_groups";
  for (const auto &g : ins->meta->ec_groups) {
    EXPECT_EQ(g.ecChainTable.value, ecTableId_.toUnderType());
    EXPECT_EQ(g.ecDataFragments, ecData_);
    EXPECT_EQ(g.ecParityFragments, ecParity_);
  }
}

// Phase 5 — rollback compat. A per-blob blob overwritten by an implicit (per-blob disabled)
// client must roll back to the implicit layout: meta.ec_groups cleared, blob readable the old
// way. The now-orphaned old per-blob fragments must be tracked for cleanup (removingGroups under
// the old etag) so an old client — which would not know to clean per-blob chains — leaks nothing.
TEST_F(KvCacheOldClientCompatTest, RollbackToImplicitIsOldClientReadable) {
  KvBlobKey key("compat-rollback", "compat-rollback", 0);

  // Step 1: per-blob write (dataA).
  std::vector<uint8_t> dataA;
  generateRandomData(dataA, randomECSize());
  auto bufSizeA = ecBufSize(dataA.size(), ecData_, ecParity_);
  std::vector<uint8_t> bufA(bufSizeA, 0);
  memcpy(bufA.data(), dataA.data(), dataA.size());
  auto rdmaA = net::RDMABuf::createFromUserBuffer(bufA.data(), bufA.size());
  KvBlobUpdate updA(key, rdmaA, dataA.size());
  auto wrA = folly::coro::blockingWait(perBlobClient_->write(kTestTable, {&updA, 1}));
  ASSERT_EQ(wrA.size(), 1u);
  ASSERT_OK(wrA[0]);
  ASSERT_FALSE(wrA[0]->meta.ec_groups.empty()) << "precondition: blob starts as per-blob";
  ETag oldEtag = wrA[0]->meta.etag;

  // Step 2: implicit client overwrites the same key (dataB).
  std::vector<uint8_t> dataB;
  generateRandomData(dataB, randomECSize());
  auto bufSizeB = ecBufSize(dataB.size(), ecData_, ecParity_);
  std::vector<uint8_t> bufB(bufSizeB, 0);
  memcpy(bufB.data(), dataB.data(), dataB.size());
  auto rdmaB = net::RDMABuf::createFromUserBuffer(bufB.data(), bufB.size());
  KvBlobUpdate updB(key, rdmaB, dataB.size());
  auto wrB = folly::coro::blockingWait(implicitClient_->write(kTestTable, {&updB, 1}));
  ASSERT_EQ(wrB.size(), 1u);
  ASSERT_OK(wrB[0]);
  ASSERT_EQ(wrB[0]->meta.storageType, StorageType::EC);
  ASSERT_TRUE(wrB[0]->overwrittenMeta.has_value()) << "overwrite should report old meta";
  ASSERT_EQ(wrB[0]->overwrittenMeta->etag, oldEtag);

  // Core invariant: the persisted blob is now implicit (no ec_groups) → an old client can read it.
  auto ins = folly::coro::blockingWait(implicitClient_->inspect(kTestTable, key));
  ASSERT_OK(ins);
  ASSERT_TRUE(ins->meta.has_value());
  ASSERT_EQ(ins->meta->storageType, StorageType::EC);
  ASSERT_TRUE(ins->meta->ec_groups.empty())
      << "after implicit overwrite the blob must roll back to implicit (old-client readable)";

  // Functional check: the implicit client reads dataB back correctly (mirrors an old client read).
  std::vector<uint8_t> readBuf(bufSizeB, 0);
  auto readRdma = net::RDMABuf::createFromUserBuffer(readBuf.data(), readBuf.size());
  KvBlobReadReq readReq(key, readRdma);
  auto rd = folly::coro::blockingWait(implicitClient_->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(rd.size(), 1u);
  ASSERT_OK(rd[0]);
  ASSERT_TRUE(rd[0]->has_value());
  ASSERT_EQ((**rd[0]).dataLength, dataB.size());
  ASSERT_EQ(memcmp(readBuf.data(), dataB.data(), dataB.size()), 0);

  // No-orphan check (best-effort): the old per-blob fragments are either overwritten in place
  // (their chains fully covered by the new implicit write → pruned, so no GcChunk residual) or
  // recorded in removingGroups for cleanup. When recorded, each entry must carry the old blob's
  // etag — that is the CAS etag GC uses to delete exactly those fragments.
  if (ins->gcInfo.has_value()) {
    for (const auto &g : ins->gcInfo->removingGroups) {
      EXPECT_EQ(g.etag, oldEtag) << "tracked orphan fragments must reference the old blob's etag";
    }
  }
}

// Enable global per_blob_ec_rollback while the table still enables per-blob EC.
// New writes use implicit placement. Reads and checks report existing per-blob data
// as missing. Writes can immediately replace that data regardless of the
// overwrite_existing_after window.
TEST_F(KvCacheOldClientCompatTest, RollbackSwitchHidesPerBlobAndOverwrites) {
  KvBlobKey key("compat-rollback-switch", "compat-rollback-switch", 0);

  // Step 1: per-blob write (dataA) via perBlobClient_.
  std::vector<uint8_t> dataA;
  generateRandomData(dataA, randomECSize());
  auto bufSizeA = ecBufSize(dataA.size(), ecData_, ecParity_);
  std::vector<uint8_t> bufA(bufSizeA, 0);
  memcpy(bufA.data(), dataA.data(), dataA.size());
  auto rdmaA = net::RDMABuf::createFromUserBuffer(bufA.data(), bufA.size());
  KvBlobUpdate updA(key, rdmaA, dataA.size());
  auto wrA = folly::coro::blockingWait(perBlobClient_->write(kTestTable, {&updA, 1}));
  ASSERT_EQ(wrA.size(), 1u);
  ASSERT_OK(wrA[0]);
  ASSERT_FALSE(wrA[0]->meta.ec_groups.empty()) << "precondition: blob starts as per-blob";

  // Step 2: build a rollback client. The table config still has per-blob ENABLED (ratio=1.0), but the
  // global per_blob_ec_rollback switch is on. overwrite_existing_after kept at the default 30s on
  // purpose — the per-blob blob is brand-new (age < 30s), so a normal implicit overwrite would be
  // rejected; allowing it here proves the rollback switch (not a zero window) opens the overwrite.
  KvCacheClientConfig rbCfg;
  KvTableConfig tc;
  tc.set_name(kTestTable);
  tc.set_chains_per_tree(4);
  tc.set_cr_chain_table_id(crTableId_);
  tc.set_cr_chain_table_version(flat::ChainTableVersion(1));
  {
    auto &pb = tc.per_blob_ec_group();
    pb.set_enabled(true);
    pb.set_chain_table_id(ecTableId_);
    pb.set_chain_table_version(flat::ChainTableVersion(1));
    pb.set_data_fragments(ecData_);
    pb.set_parity_fragments(ecParity_);
    pb.set_key_ratio(1.0);
    pb.set_random_group_id(true);
  }
  rbCfg.set_per_blob_ec_rollback(true);
  setTableConfig(rbCfg, kTestTable, tc);
  auto rbStorage = createStorageConfig();
  auto rbClient = std::make_unique<KvCacheClient>(rbCfg, rbStorage, *fsClient_->mgmtd_client());
  ASSERT_TRUE(rbClient->start(folly::getGlobalCPUExecutor()));

  // Step 3: read under rollback → not found (per-blob hidden).
  std::vector<uint8_t> readBuf(bufSizeA, 0);
  auto readRdma = net::RDMABuf::createFromUserBuffer(readBuf.data(), readBuf.size());
  KvBlobReadReq readReq(key, readRdma);
  auto rd = folly::coro::blockingWait(rbClient->read(kTestTable, {&readReq, 1}, false));
  ASSERT_EQ(rd.size(), 1u);
  ASSERT_OK(rd[0]);
  ASSERT_FALSE(rd[0]->has_value()) << "rollback: per-blob blob must read as not-found";

  // Step 4: check (metaOnly read) under rollback → not found.
  KvBlobReadReq checkReq(key, readRdma);
  auto ck = folly::coro::blockingWait(rbClient->read(kTestTable, {&checkReq, 1}, true));
  ASSERT_EQ(ck.size(), 1u);
  ASSERT_OK(ck[0]);
  ASSERT_FALSE(ck[0]->has_value()) << "rollback: check must report per-blob blob as not-found";

  // Step 5: write under rollback overwrites the existing per-blob immediately and writes implicit.
  std::vector<uint8_t> dataB;
  generateRandomData(dataB, randomECSize());
  auto bufSizeB = ecBufSize(dataB.size(), ecData_, ecParity_);
  std::vector<uint8_t> bufB(bufSizeB, 0);
  memcpy(bufB.data(), dataB.data(), dataB.size());
  auto rdmaB = net::RDMABuf::createFromUserBuffer(bufB.data(), bufB.size());
  KvBlobUpdate updB(key, rdmaB, dataB.size());
  auto wrB = folly::coro::blockingWait(rbClient->write(kTestTable, {&updB, 1}));
  ASSERT_EQ(wrB.size(), 1u);
  ASSERT_OK(wrB[0]) << "rollback: write must overwrite existing per-blob without time-window block";
  ASSERT_EQ(wrB[0]->meta.storageType, StorageType::EC);
  ASSERT_TRUE(wrB[0]->meta.ec_groups.empty()) << "rollback: new write must be implicit (no ec_groups)";

  // Step 6: the blob is now implicit — the implicit client reads dataB back correctly.
  std::vector<uint8_t> readBuf2(bufSizeB, 0);
  auto readRdma2 = net::RDMABuf::createFromUserBuffer(readBuf2.data(), readBuf2.size());
  KvBlobReadReq readReq2(key, readRdma2);
  auto rd2 = folly::coro::blockingWait(implicitClient_->read(kTestTable, {&readReq2, 1}, false));
  ASSERT_EQ(rd2.size(), 1u);
  ASSERT_OK(rd2[0]);
  ASSERT_TRUE(rd2[0]->has_value());
  ASSERT_EQ((**rd2[0]).dataLength, dataB.size());
  ASSERT_EQ(memcmp(readBuf2.data(), dataB.data(), dataB.size()), 0);

  rbClient->stop();
}

// Phase 4 — delete compat. Removing a new client's implicit EC blob produces the implicit GcInfo
// form: implicitCleanable, implicitEtag == removed blob's etag, and no per-blob removingGroups.
// This is exactly the cleanup state an old client / old-style GC produces and understands.
TEST_F(KvCacheOldClientCompatTest, ImplicitRemoveProducesImplicitGc) {
  std::vector<uint8_t> data;
  generateRandomData(data, randomECSize());
  auto totalBufSize = ecBufSize(data.size(), ecData_, ecParity_);
  std::vector<uint8_t> bufData(totalBufSize, 0);
  memcpy(bufData.data(), data.data(), data.size());
  auto rdmaBuf = net::RDMABuf::createFromUserBuffer(bufData.data(), bufData.size());

  KvBlobKey key("compat-impl-remove", "compat-impl-remove", 0);
  KvBlobUpdate update(key, rdmaBuf, data.size());
  auto wr = folly::coro::blockingWait(implicitClient_->write(kTestTable, {&update, 1}));
  ASSERT_EQ(wr.size(), 1u);
  ASSERT_OK(wr[0]);
  ASSERT_TRUE(wr[0]->meta.ec_groups.empty());

  auto rm = folly::coro::blockingWait(implicitClient_->remove(kTestTable, {&key, 1}));
  ASSERT_EQ(rm.size(), 1u);
  ASSERT_OK(rm[0]);
  auto &rmRsp = *rm[0];
  ASSERT_TRUE(rmRsp.removedMeta.has_value());
  ASSERT_EQ(rmRsp.removedMeta->storageType, StorageType::EC);
  ASSERT_TRUE(rmRsp.removedMeta->ec_groups.empty());
  ASSERT_TRUE(rmRsp.gcInfo.has_value()) << "implicit EC remove leaves a GcChunk for fragment cleanup";
  EXPECT_TRUE(rmRsp.gcInfo->implicitCleanable()) << "old-style implicit cleanup path";
  EXPECT_EQ(rmRsp.gcInfo->implicitEtag, rmRsp.removedMeta->etag);
  EXPECT_TRUE(rmRsp.gcInfo->removingGroups.empty()) << "implicit blob has no per-blob groups to clean";
}

}  // namespace
}  // namespace hf3fs::testing
