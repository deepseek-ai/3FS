#include <algorithm>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "chunk_engine/src/cxx.rs.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageMessenger.h"
#include "common/monitor/Monitor.h"
#include "common/utils/Size.h"
#include "fbs/storage/Common.h"
#include "storage/service/HotChunkCache.h"
#include "storage/service/StorageServer.h"
#include "storage/service/TopK.h"
#include "storage/store/ChunkEngine.h"
#include "storage/sync/VerifyWorker.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

TEST(TestTopKCms, LiveCountAndIntervalReset) {
  ChainId chainId(1);
  ChunkId chunkId(1, 1);
  ChunkId otherChunkId(2, 2);

  TopK::Config cfg;
  cfg.set_k(4);
  cfg.set_sample(1.0);
  TopK topk(cfg);

  ASSERT_EQ(topk.count(chainId, chunkId), 0);
  for (int i = 0; i < 8; ++i) {
    topk.add(chainId, chunkId);
  }
  // counts of the current interval are visible immediately (live count-min sketch query).
  ASSERT_EQ(topk.count(chainId, chunkId), 8);
  ASSERT_EQ(topk.count(chainId, otherChunkId), 0);

  // `log()` finishes the interval and resets the sketch; the next interval starts from scratch.
  topk.log(cfg);
  ASSERT_EQ(topk.count(chainId, chunkId), 0);
  for (int i = 0; i < 3; ++i) {
    topk.add(chainId, chunkId);
  }
  ASSERT_EQ(topk.count(chainId, chunkId), 3);
}

TEST(TestTopKCms, SampledCountIsScaledBack) {
  ChainId chainId(1);
  ChunkId chunkId(1, 1);

  TopK::Config cfg;
  cfg.set_k(4);
  cfg.set_sample(0.25);
  TopK topk(cfg);

  for (int i = 0; i < 10000; ++i) {
    topk.add(chainId, chunkId);
  }
  // ~2500 samples scaled back by 1/0.25; allow generous tolerance for sampling noise.
  auto cnt = topk.count(chainId, chunkId);
  ASSERT_GT(cnt, 8000);
  ASSERT_LT(cnt, 12000);
}

TEST(TestTopKCms, DisabledWhenKIsZero) {
  ChainId chainId(1);
  ChunkId chunkId(1, 1);

  TopK::Config cfg;
  cfg.set_k(0);
  cfg.set_sample(1.0);
  TopK topk(cfg);

  for (int i = 0; i < 8; ++i) {
    topk.add(chainId, chunkId);
  }
  ASSERT_EQ(topk.count(chainId, chunkId), 0);

  // enable via hot config update applied by log().
  cfg.set_k(4);
  topk.log(cfg);
  for (int i = 0; i < 8; ++i) {
    topk.add(chainId, chunkId);
  }
  ASSERT_EQ(topk.count(chainId, chunkId), 8);
}

class TestHotChunkCache : public UnitTestFabric, public ::testing::Test {
 protected:
  TestHotChunkCache()
      : UnitTestFabric(SystemSetupConfig{
            128_KB /*chunkSize*/,
            1 /*numChains*/,
            1 /*numReplicas*/,
            1 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());

    auto &components = StorageServerHelper::components(*storageServers_.front());

    // make the top-k statistics deterministic: no sampling.
    auto &topChunksConfig = const_cast<TopK::Config &>(components.config.top_chunks());
    topChunksConfig.set_sample(1.0);
    topChunksConfig.set_k(16);
    topChunksConfig.set_interval(1_h);
    components.topChunks.log(topChunksConfig);  // apply the new config.

    // enable the hot chunk cache. the admission threshold starts effectively disabled and
    // is lowered per-test (hot-updated config item, read at use time): asserting on exact
    // live read counts would be flaky, since any client-side retry (routing refresh,
    // timeout) re-executes batchRead on the server and inflates the count.
    auto &cacheConfig = const_cast<HotChunkCache::Config &>(components.config.hot_chunk_cache());
    cacheConfig.set_enable(true);
    cacheConfig.set_admission_read_count(1000000);
  }

  void TearDown() override { tearDownStorageSystem(); }
  HotChunkCache &hotChunkCache() { return StorageServerHelper::components(*storageServers_.front()).hotChunkCache; }

  IOResult readAsUser(ChainId chainId,
                      ChunkId chunkId,
                      std::span<uint8_t> buffer,
                      uint32_t offset = 0,
                      uint32_t length = 0,
                      flat::Uid uid = flat::Uid(10)) {
    return readFromChunk(chainId, chunkId, buffer, offset, length, {}, flat::UserInfo(uid));
  }

  void setAdmissionReadCount(uint32_t count) {
    auto &components = StorageServerHelper::components(*storageServers_.front());
    auto &cacheConfig = const_cast<HotChunkCache::Config &>(components.config.hot_chunk_cache());
    cacheConfig.set_admission_read_count(count);
  }
};

TEST_F(TestHotChunkCache, InlineChunksAreExcludedFromTopK) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  auto &cacheConfig = const_cast<HotChunkCache::Config &>(components.config.hot_chunk_cache());
  auto &topChunks = components.topChunks;
  const ChunkId inlineChunkId(2, 0);
  const ChunkId diskChunkId(2, 1);
  std::vector<uint8_t> chunkData(1_KB, 0x5A);
  auto regRes = storageClient_->registerIOBuffer(chunkData.data(), chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);
  auto writeIO = storageClient_->createWriteIO(firstChainId_,
                                               inlineChunkId,
                                               0,
                                               chunkData.size(),
                                               setupConfig_.chunk_size(),
                                               chunkData.data(),
                                               &ioBuffer,
                                               UpdateFlags::InlineChunk,
                                               "" /*expectedTag*/,
                                               "" /*desiredTag*/);
  folly::coro::blockingWait(storageClient_->write(writeIO, flat::UserInfo(), client::WriteOptions()));
  ASSERT_OK(writeIO.result.lengthInfo);
  ASSERT_OK(writeToChunk(firstChainId_, diskChunkId, chunkData).lengthInfo);

  auto listOp = storageClient_->createListChunksOp(firstChainId_, inlineChunkId, diskChunkId, 1);
  folly::coro::blockingWait(storageClient_->listChunks({&listOp, 1}, flat::UserInfo()));
  ASSERT_OK(listOp.result.statusCode);
  ASSERT_EQ(listOp.result.chunkMetaVec.size(), 1);
  ASSERT_EQ(listOp.result.chunkMetaVec.front().inlineData.size(), chunkData.size());

  // Inline storage, rather than payload size or the cache enable switch, decides whether
  // reads contribute to TopK. Neither chunk reaches the cache admission threshold here.
  std::vector<uint8_t> readBuf(chunkData.size());
  for (bool cacheEnabled : {false, true}) {
    SCOPED_TRACE(cacheEnabled);
    cacheConfig.set_enable(cacheEnabled);
    for (int i = 0; i < 3; ++i) {
      std::fill(readBuf.begin(), readBuf.end(), 0);
      ASSERT_OK(readFromChunk(firstChainId_, inlineChunkId, readBuf).lengthInfo);
      ASSERT_EQ(readBuf, chunkData);
    }
    ASSERT_EQ(topChunks.count(firstChainId_, inlineChunkId), 0);

    auto diskCountBefore = topChunks.count(firstChainId_, diskChunkId);
    ASSERT_OK(readFromChunk(firstChainId_, diskChunkId, readBuf).lengthInfo);
    ASSERT_EQ(readBuf, chunkData);
    ASSERT_GT(topChunks.count(firstChainId_, diskChunkId), diskCountBefore);
    ASSERT_EQ(hotChunkCache().totalEntries(), 0);
  }
}

TEST_F(TestHotChunkCache, ReadHotChunkFromCache) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1, 1);
  auto &cache = hotChunkCache();

  // 1. write a chunk (larger than the inline threshold).
  std::vector<uint8_t> chunkData(64_KB);
  for (size_t i = 0; i < chunkData.size(); ++i) {
    chunkData[i] = uint8_t(i % 251);
  }
  auto writeRes = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(writeRes.lengthInfo);

  // 2. read repeatedly: the live count stays far below the (effectively disabled) admission
  //    threshold, so no population happens regardless of client-side retries.
  std::vector<uint8_t> readBuf(chunkData.size());
  for (int i = 0; i < 3; ++i) {
    auto readRes = readAsUser(chainId, chunkId, readBuf);
    ASSERT_OK(readRes.lengthInfo);
    ASSERT_EQ(*readRes.lengthInfo, chunkData.size());
    ASSERT_EQ(readBuf, chunkData);
  }
  ASSERT_EQ(cache.totalEntries(), 0);

  // 3. lower the admission threshold so the accumulated live count is guaranteed to reach
  //    it: the next read populates the cache by itself (the read job is expanded to the
  //    whole chunk, no background threads).
  setAdmissionReadCount(1);
  std::fill(readBuf.begin(), readBuf.end(), 0);
  auto readRes = readAsUser(chainId, chunkId, readBuf);
  ASSERT_OK(readRes.lengthInfo);
  ASSERT_EQ(readBuf, chunkData);
  ASSERT_EQ(cache.totalEntries(), 1);

  // 4. subsequent reads are served from the cache and return correct data (both full reads
  //    and misaligned partial reads).
  auto hitsBefore = cache.hitCount();
  std::fill(readBuf.begin(), readBuf.end(), 0);
  readRes = readAsUser(chainId, chunkId, readBuf);
  ASSERT_OK(readRes.lengthInfo);
  ASSERT_EQ(readBuf, chunkData);
  ASSERT_GT(cache.hitCount(), hitsBefore);

  const uint32_t partialOffset = 4099;
  const uint32_t partialLength = 8191;
  std::vector<uint8_t> partialBuf(partialLength);
  readRes = readAsUser(chainId, chunkId, partialBuf, partialOffset, partialLength);
  ASSERT_OK(readRes.lengthInfo);
  ASSERT_EQ(*readRes.lengthInfo, partialLength);
  ASSERT_TRUE(std::equal(partialBuf.begin(), partialBuf.end(), chunkData.begin() + partialOffset));

  // 5. overwrite the chunk: the cached copy must never be served again. the chunk still
  //    passes the admission threshold, so the first read after the overwrite repopulates
  //    the cache with the new content, and the next read hits it.
  std::vector<uint8_t> newData(32_KB);
  for (size_t i = 0; i < newData.size(); ++i) {
    newData[i] = uint8_t((i * 7 + 3) % 249);
  }
  writeRes = writeToChunk(chainId, chunkId, newData);
  ASSERT_OK(writeRes.lengthInfo);

  std::vector<uint8_t> newReadBuf(newData.size());
  readRes = readAsUser(chainId, chunkId, newReadBuf);
  ASSERT_OK(readRes.lengthInfo);
  ASSERT_EQ(*readRes.lengthInfo, newData.size());
  ASSERT_EQ(newReadBuf, newData);
  ASSERT_EQ(cache.totalEntries(), 1);

  auto hits = cache.hitCount();
  std::fill(newReadBuf.begin(), newReadBuf.end(), 0);
  readRes = readAsUser(chainId, chunkId, newReadBuf);
  ASSERT_OK(readRes.lengthInfo);
  ASSERT_EQ(newReadBuf, newData);
  ASSERT_GT(cache.hitCount(), hits);
}

TEST_F(TestHotChunkCache, MixedBatchReadWithCachedUnalignedTail) {
  auto *client = dynamic_cast<client::StorageClientImpl *>(storageClient_.get());
  ASSERT_NE(client, nullptr);
  const ChunkId hotChunk(1, 1);
  const ChunkId coldChunk(1, 2);
  const uint32_t hotLength = 64_KB + 987;
  const uint32_t hotOffset = 64_KB - 37;
  const uint32_t coldOffset = 83;
  const uint32_t readLength = 2_KB;
  const uint8_t untouched = 0xA5;
  std::vector<uint8_t> hotData(hotLength);
  for (size_t i = 0; i < hotData.size(); ++i) {
    hotData[i] = uint8_t((i + i / 17) % 251);
  }
  std::vector<uint8_t> coldData(16_KB, 0x5A);
  ASSERT_OK(writeToChunk(firstChainId_, hotChunk, hotData).lengthInfo);
  ASSERT_OK(writeToChunk(firstChainId_, coldChunk, coldData).lengthInfo);

  auto &cache = hotChunkCache();
  setAdmissionReadCount(1);
  std::vector<uint8_t> warmup(readLength);
  ASSERT_OK(readAsUser(firstChainId_, hotChunk, warmup).lengthInfo);
  ASSERT_EQ(cache.totalEntries(), 1);
  setAdmissionReadCount(1000000);

  clientConfig_.set_max_inline_read_bytes(0);
  client::ReadOptions options;
  options.set_enableChecksum(true);
  for (auto [pull, extraInlineReads] : {std::pair{false, 0}, std::pair{true, 0}, std::pair{true, 8}}) {
    SCOPED_TRACE(pull);
    SCOPED_TRACE(extraInlineReads);
    clientConfig_.set_enable_batch_read_rdma_pull(pull);
    std::vector<uint8_t> output(3 * readLength, untouched);
    auto registered = storageClient_->registerIOBuffer(output.data(), output.size());
    ASSERT_OK(registered);
    auto buffer = std::move(*registered);
    auto *coldDestination = output.data() + readLength;
    auto *eofDestination = coldDestination + readLength;
    std::vector<client::ReadIO> reads;
    reads.reserve(4 + extraInlineReads);
    reads.push_back(
        storageClient_->createReadIO(firstChainId_, hotChunk, hotOffset, readLength, output.data(), &buffer));
    reads.push_back(
        storageClient_->createReadIO(firstChainId_, coldChunk, coldOffset, readLength, coldDestination, &buffer));
    reads.push_back(storageClient_->createReadIO(firstChainId_, hotChunk, hotOffset, readLength, nullptr, nullptr));
    reads.push_back(
        storageClient_->createReadIO(firstChainId_, hotChunk, hotLength, readLength, eofDestination, &buffer));
    // Each of these reads covers two checksum fragments. Together with the other hits
    // they put this batch over the read-pool budget so the AIO worker serves the hits.
    for (int i = 0; i < extraInlineReads; ++i) {
      reads.push_back(storageClient_->createReadIO(firstChainId_, hotChunk, hotOffset, readLength, nullptr, nullptr));
    }

    const auto hitsBefore = cache.hitCount();
    const auto missesBefore = cache.missCount();
    auto mixedRead = client->createMultiReadIO(reads);
    ASSERT_OK(
        folly::coro::blockingWait(client->batchMultiRead({&mixedRead, 1}, flat::UserInfo(flat::Uid(10)), options)));
    for (const auto &read : reads) {
      ASSERT_OK(read.result.lengthInfo);
      EXPECT_EQ(read.requestId, reads.front().requestId);
    }

    const auto expectedHot = std::span(hotData).subspan(hotOffset);
    const auto expectedCold = std::span(coldData).subspan(coldOffset, readLength);
    const auto rdmaHot = std::span(output).first(readLength);
    EXPECT_EQ(*reads[0].result.lengthInfo, expectedHot.size());
    EXPECT_TRUE(reads[0].result.allocatedBuf.data.empty());
    EXPECT_TRUE(std::ranges::equal(rdmaHot.first(expectedHot.size()), expectedHot));
    EXPECT_TRUE(std::ranges::all_of(rdmaHot.subspan(expectedHot.size()), [=](auto byte) { return byte == untouched; }));
    EXPECT_EQ(*reads[1].result.lengthInfo, expectedCold.size());
    EXPECT_TRUE(std::ranges::equal(std::span(output).subspan(readLength, readLength), expectedCold));
    EXPECT_EQ(*reads[2].result.lengthInfo, expectedHot.size());
    EXPECT_TRUE(std::ranges::equal(reads[2].result.allocatedBuf.data, expectedHot));
    EXPECT_EQ(reads[2].result.checksum, reads[0].result.checksum);
    EXPECT_EQ(*reads[3].result.lengthInfo, 0);
    EXPECT_TRUE(std::ranges::all_of(std::span(output).last(readLength), [=](auto byte) { return byte == untouched; }));
    for (const auto &read : std::span(reads).subspan(4)) {
      EXPECT_EQ(*read.result.lengthInfo, expectedHot.size());
      EXPECT_TRUE(std::ranges::equal(read.result.allocatedBuf.data, expectedHot));
      EXPECT_EQ(read.result.checksum, reads[0].result.checksum);
    }
    EXPECT_GE(cache.hitCount(), hitsBefore + 3 + extraInlineReads);
    EXPECT_GT(cache.missCount(), missesBefore);
    EXPECT_EQ(cache.totalEntries(), 1);
  }
}

TEST_F(TestHotChunkCache, HotUpdateAdmissionReadRatio) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  ASSERT_OK(components.verifyWorker.stopAndJoin());
  auto &cacheConfig = serverConfigs_.front().hot_chunk_cache();
  auto &cache = hotChunkCache();

  const ChunkId firstChunk(1, 1);
  const ChunkId secondChunk(1, 2);
  std::vector<uint8_t> chunkData(50_KB);
  for (size_t i = 0; i < chunkData.size(); ++i) {
    chunkData[i] = uint8_t(i % 251);
  }
  ASSERT_OK(writeToChunk(firstChainId_, firstChunk, chunkData).lengthInfo);
  ASSERT_OK(writeToChunk(firstChainId_, secondChunk, chunkData).lengthInfo);
  ASSERT_EQ(cache.totalEntries(), 0);

  ASSERT_OK(cacheConfig.atomicallyUpdate(std::string_view{"admission_read_ratio = 0.14"}));
  const uint32_t thresholdLength = 7_KB;
  setAdmissionReadCount(1);
  std::vector<uint8_t> readBuf(chunkData.size());
  // The request extends past the chunk and returns one byte less than the threshold.
  const uint32_t clippedOffset = chunkData.size() - thresholdLength + 1;
  auto readRes = readAsUser(firstChainId_, firstChunk, readBuf, clippedOffset);
  ASSERT_OK(readRes.lengthInfo);
  EXPECT_EQ(*readRes.lengthInfo, thresholdLength - 1);
  EXPECT_TRUE(std::equal(chunkData.begin() + clippedOffset, chunkData.end(), readBuf.begin()));
  ASSERT_EQ(cache.totalEntries(), 0);

  setAdmissionReadCount(1000000);
  const uint32_t partialOffset = 4099;
  std::vector<uint8_t> partialBuf(thresholdLength);
  readRes = readAsUser(firstChainId_, firstChunk, partialBuf, partialOffset, thresholdLength);
  ASSERT_OK(readRes.lengthInfo);
  EXPECT_EQ(*readRes.lengthInfo, thresholdLength);
  EXPECT_TRUE(std::equal(partialBuf.begin(), partialBuf.end(), chunkData.begin() + partialOffset));
  ASSERT_EQ(cache.totalEntries(), 1);

  ASSERT_OK(cacheConfig.atomicallyUpdate(std::string_view{"admission_read_ratio = 0.0"}));
  std::fill(readBuf.begin(), readBuf.end(), 0);
  auto hitsBefore = cache.hitCount();
  ASSERT_OK(readAsUser(firstChainId_, firstChunk, readBuf).lengthInfo);
  EXPECT_EQ(readBuf, chunkData);
  EXPECT_GT(cache.hitCount(), hitsBefore);

  std::fill(readBuf.begin(), readBuf.end(), 0);
  ASSERT_OK(readAsUser(firstChainId_, secondChunk, readBuf).lengthInfo);
  EXPECT_EQ(readBuf, chunkData);
  EXPECT_EQ(cache.totalEntries(), 1);

  setAdmissionReadCount(1);
  ASSERT_OK(readAsUser(firstChainId_, secondChunk, partialBuf, 0, 4_KB).lengthInfo);
  EXPECT_EQ(cache.totalEntries(), 2);
}

TEST_F(TestHotChunkCache, UidsBelowTenDoNotPopulateCache) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  ASSERT_OK(components.verifyWorker.stopAndJoin());
  auto &cacheConfig = serverConfigs_.front().hot_chunk_cache();
  auto &cache = hotChunkCache();
  setAdmissionReadCount(1);

  const flat::Uid lowUid(9);
  const ChunkId chunkId(1, 1);
  std::vector<uint8_t> chunkData(64_KB, 0x5A);
  ASSERT_OK(writeToChunk(firstChainId_, chunkId, chunkData).lengthInfo);
  std::vector<uint8_t> readBuf(chunkData.size());

  for (std::string_view config : {"admission_read_ratio = 0.0", "admission_read_ratio = 0.5"}) {
    SCOPED_TRACE(config);
    ASSERT_OK(cacheConfig.atomicallyUpdate(config));
    cache.clear();

    std::fill(readBuf.begin(), readBuf.end(), 0);
    ASSERT_OK(readAsUser(firstChainId_, chunkId, readBuf, 0, 0, lowUid).lengthInfo);
    EXPECT_EQ(readBuf, chunkData);
    ASSERT_EQ(cache.totalEntries(), 0);

    ASSERT_OK(readAsUser(firstChainId_, chunkId, readBuf).lengthInfo);
    ASSERT_EQ(cache.totalEntries(), 1);

    auto hitsBefore = cache.hitCount();
    std::fill(readBuf.begin(), readBuf.end(), 0);
    ASSERT_OK(readAsUser(firstChainId_, chunkId, readBuf, 0, 0, lowUid).lengthInfo);
    EXPECT_EQ(readBuf, chunkData);
    EXPECT_GT(cache.hitCount(), hitsBefore);
  }
}

TEST_F(TestHotChunkCache, ReportsCacheUsageWithCleanupDisabled) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  ASSERT_OK(components.verifyWorker.stopAndJoin());
  auto &cacheConfig = serverConfigs_.front().hot_chunk_cache();
  cacheConfig.set_cleanup_interval(0_s);
  setAdmissionReadCount(1);

  auto waitForUsage = [](int64_t expectedCount, int64_t expectedBytes) {
    auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
    int64_t chunkCount = -1;
    int64_t memoryBytes = -1;
    const auto deadline = RelativeTime::now() + 3_s;
    do {
      chunkCount = -1;
      memoryBytes = -1;
      std::vector<monitor::Sample> samples;
      collector.collectAll(0, samples, false);
      for (const auto &sample : samples) {
        if (sample.isNumber() && sample.name == "storage.hot_chunk_cache.chunk_count") {
          chunkCount = sample.number();
        }
        if (sample.isNumber() && sample.name == "storage.hot_chunk_cache.memory_bytes") {
          memoryBytes = sample.number();
        }
      }
      if (chunkCount == expectedCount && memoryBytes == expectedBytes) {
        return ::testing::AssertionSuccess();
      }
      std::this_thread::sleep_for(10_ms);
    } while (RelativeTime::now() < deadline);
    return ::testing::AssertionFailure() << "Expected cache usage " << expectedCount << " chunks, " << expectedBytes
                                         << " bytes, observed " << chunkCount << " chunks, " << memoryBytes << " bytes";
  };

  ASSERT_TRUE(waitForUsage(0, 0));
  const ChunkId chunkId(1, 1);
  std::vector<uint8_t> chunkData(64_KB, 0x5A);
  ASSERT_OK(writeToChunk(firstChainId_, chunkId, chunkData).lengthInfo);
  std::vector<uint8_t> readBuf(chunkData.size());
  ASSERT_OK(readAsUser(firstChainId_, chunkId, readBuf).lengthInfo);
  ASSERT_EQ(hotChunkCache().totalEntries(), 1);
  ASSERT_GT(hotChunkCache().totalBytes(), 0);
  ASSERT_TRUE(waitForUsage(1, hotChunkCache().totalBytes()));
  ASSERT_OK(cacheConfig.atomicallyUpdate(std::string_view{"enable = false"}));
  EXPECT_TRUE(waitForUsage(0, 0));
}

TEST_F(TestHotChunkCache, BackgroundEvictsReplacedMetadataWithoutAnotherRead) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  auto &config = const_cast<HotChunkCache::Config &>(components.config.hot_chunk_cache());
  config.set_cleanup_interval(0_s);
  setAdmissionReadCount(1);

  // VerifyWorker's background reads still look up cache entries. Disable them so a
  // lookup after the metadata reload cannot remove the stale entry before CheckWorker.
  auto &verifyConfig = const_cast<VerifyWorker::Config &>(components.config.verify_worker());
  verifyConfig.set_enable_verify(false);
  verifyConfig.set_enable_resync(false);

  const ChunkId chunkId(1, 2);
  std::vector<uint8_t> data(64_KB, 0x5A);
  ASSERT_OK(writeToChunk(firstChainId_, chunkId, data).lengthInfo);
  std::vector<uint8_t> readBuf(data.size());
  ASSERT_OK(readAsUser(firstChainId_, chunkId, readBuf).lengthInfo);
  ASSERT_EQ(readBuf, data);
  ASSERT_EQ(hotChunkCache().totalEntries(), 1);

  // Resolve the chunk-engine key the server's read path used for this chunk.
  auto snapshot = components.targetMap.snapshot();
  ASSERT_EQ(snapshot->getTargets().size(), 1);
  const auto &target = snapshot->getTargets().begin()->second;
  ASSERT_NE(target.storageTarget, nullptr);
  const auto prefix = target.storageTarget->prefixId();
  std::string key(reinterpret_cast<const char *>(&prefix), sizeof(prefix));
  key.append(chunkId.data());
  ASSERT_EQ(components.storageTargets.engines().size(), 1);
  auto &engine = *components.storageTargets.engines().front();

  // Take the engine's own strong reference to the cached chunk. The cache entry's
  // weak identity refers to this Arc allocation, so holding it makes the moment the
  // entry becomes reclaimable deterministic instead of depending on when the
  // populate read job drops its reference.
  std::string error;
  const chunk_engine::Chunk *pinnedIdentity = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
  bool pinnedReleased = false;
  SCOPE_EXIT {
    if (!pinnedReleased) {
      engine.release_raw_chunk(pinnedIdentity);
    }
  };
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(pinnedIdentity, nullptr);

  // Replace only the metadata Arc, bypassing the write path's explicit cache
  // invalidation. The replaced chunk must be a fresh Arc: that is what makes the
  // cached object's identity stale, and what the CheckWorker must reclaim.
  chunk_engine::GetReq req{};
  req.chunk_id = ChunkEngine::toSlice(key);
  req.update_primary_ts = true;
  engine.get_raw_chunks(rust::Slice<chunk_engine::GetReq>{&req, 1}, false, error);
  SCOPE_EXIT {
    if (req.chunk_ptr != nullptr) {
      engine.release_raw_chunk(req.chunk_ptr);
    }
  };
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(req.chunk_ptr, nullptr);
  ASSERT_NE(req.chunk_ptr, pinnedIdentity);

  // The metadata Arc is replaced, but the entry still has a strong owner of the old
  // identity (this test), so the CheckWorker must leave it alone. This also
  // exercises a live cleanup_interval update.
  config.set_cleanup_interval(10_ms);
  std::this_thread::sleep_for(200_ms);
  EXPECT_EQ(hotChunkCache().totalEntries(), 1);

  // Drop the last strong owner: the entry is now reclaimable, and only the running
  // CheckWorker can remove it. No lookup or explicit eviction happens while waiting.
  engine.release_raw_chunk(pinnedIdentity);
  pinnedReleased = true;
  engine.release_raw_chunk(req.chunk_ptr);
  req.chunk_ptr = nullptr;
  const auto deadline = RelativeTime::now() + 30_s;
  while (hotChunkCache().totalEntries() != 0 && RelativeTime::now() < deadline) {
    std::this_thread::sleep_for(10_ms);
  }
  EXPECT_EQ(hotChunkCache().totalEntries(), 0);
  EXPECT_EQ(hotChunkCache().totalBytes(), 0);

  std::fill(readBuf.begin(), readBuf.end(), 0);
  ASSERT_OK(readFromChunk(firstChainId_, chunkId, readBuf).lengthInfo);
  EXPECT_EQ(readBuf, data);
}

TEST_F(TestHotChunkCache, ForceVerifyChecksumBypassesHotChunkCache) {
  auto &server = *storageServers_.front();
  auto &components = StorageServerHelper::components(server);
  auto &storageConfig = const_cast<StorageOperator::Config &>(components.config.storage());
  storageConfig.set_verify_all_fragments(false);
  auto &verifyConfig = const_cast<VerifyWorker::Config &>(components.config.verify_worker());
  verifyConfig.set_enable_verify(false);
  verifyConfig.set_enable_resync(false);
  ASSERT_OK(components.verifyWorker.stopAndJoin());
  setAdmissionReadCount(1);

  const ChunkId chunkId(1, 3);
  std::vector<uint8_t> data(64_KB, 0xA5);
  ASSERT_OK(writeToChunk(firstChainId_, chunkId, data).lengthInfo);
  std::vector<uint8_t> readBuf(data.size());
  ASSERT_OK(readAsUser(firstChainId_, chunkId, readBuf).lengthInfo);
  ASSERT_EQ(readBuf, data);
  ASSERT_EQ(hotChunkCache().totalEntries(), 1);

  auto targetResult = components.targetMap.getByChainId(VersionedChainId{firstChainId_}, true);
  ASSERT_OK(targetResult);
  auto target = *targetResult;
  ASSERT_NE(target->storageTarget, nullptr);
  auto &engine = const_cast<chunk_engine::Engine &>(*components.storageTargets.engines().at(target->diskIndex));

  std::string key;
  key.reserve(sizeof(target->prefixId) + chunkId.data().size());
  key.append(reinterpret_cast<const char *>(&target->prefixId), sizeof(target->prefixId));
  key.append(chunkId.data());
  std::string error;
  const auto *rawChunk = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(rawChunk, nullptr);
  SCOPE_EXIT { engine.release_raw_chunk(rawChunk); };

  const auto fdAndOffset = rawChunk->fd_and_offset();
  const uint8_t corruptedByte = data.front() ^ 0xFF;
  ASSERT_EQ(::pwrite(fdAndOffset.normal_fd, &corruptedByte, 1, fdAndOffset.offset), 1);

  const auto hitsBefore = hotChunkCache().hitCount();
  BatchReadReq req;
  req.payloads.emplace_back();
  req.payloads.back().key = GlobalKey{target->vChainId, chunkId};
  req.payloads.back().length = data.size();
  req.checksumType = ChecksumType::CRC32C;
  BITFLAGS_SET(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT);
  BITFLAGS_SET(req.featureFlags, FeatureFlags::FORCE_VERIFY_CHECKSUM);

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestHotChunkCache"));
  auto serverAddress = server.groups().front()->addressList().front();
  auto rsp = folly::coro::blockingWait(messenger.batchRead(serverAddress, req));
  ASSERT_OK(rsp);
  ASSERT_EQ(rsp->results.size(), 1);
  ASSERT_ERROR(rsp->results.front().lengthInfo, StorageCode::kChecksumMismatch);
  EXPECT_EQ(hotChunkCache().hitCount(), hitsBefore);
}

}  // namespace
}  // namespace hf3fs::storage
