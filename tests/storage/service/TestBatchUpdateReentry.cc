#include <chrono>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageMessenger.h"
#include "common/monitor/Monitor.h"
#include "common/net/Client.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

/// Helper: build a batch UpdateReq containing REMOVE(chunkA) + WRITE(chunkB)
/// that mimics a KvCache blob-client batch (inline data, FailIfExists, desiredTag, etc.).
/// The request is addressed to a single chain and sent via the `update` RPC (the
/// forwarding path), with `fromClient = false` and `skipDeduplication` (true by default).
static UpdateReq makeBatchUpdateReq(ChainId chainId,
                                    flat::ChainVersion chainVer,
                                    ChunkId removeChunkId,
                                    ChunkId writeChunkId,
                                    std::span<const uint8_t> writeData,
                                    ETag removeExpectedTag,
                                    ETag writeDesiredTag,
                                    uint32_t chunkSize,
                                    ChecksumInfo writeChecksum,
                                    ClientId clientId,
                                    ChannelId removeChannelId,
                                    ChannelSeqNum removeSeqNum,
                                    ChannelId writeChannelId,
                                    ChannelSeqNum writeSeqNum,
                                    bool skipDeduplication = true) {
  // --- REMOVE payload (head of the linked list) ---
  UpdateIO removeIO;
  removeIO.offset = 0;
  removeIO.length = 0;
  removeIO.chunkSize = 0;
  removeIO.key.vChainId = {chainId, chainVer};
  removeIO.key.chunkId = removeChunkId;
  removeIO.updateVer = ChunkVer{1};
  removeIO.updateType = UpdateType::REMOVE;
  removeIO.expectedTag = removeExpectedTag;
  removeIO.desiredTag = ETag{};
  removeIO.flags = UpdateFlags::FailIfExists | UpdateFlags::FromBlobClient;
  removeIO.tag = UpdateIOTag{.requestId = RequestId{1}, .channel = {removeChannelId, removeSeqNum}};

  // --- WRITE payload (next in linked list) ---
  auto writeIO = std::make_unique<UpdateIO>();
  writeIO->offset = 0;
  writeIO->length = writeData.size();
  writeIO->chunkSize = chunkSize;
  writeIO->key.vChainId = {chainId, chainVer};
  writeIO->key.chunkId = writeChunkId;
  writeIO->updateVer = ChunkVer{1};
  writeIO->updateType = UpdateType::WRITE;
  writeIO->checksum = writeChecksum;
  writeIO->inlinebuf.data.assign(writeData.begin(), writeData.end());
  writeIO->desiredTag = writeDesiredTag;
  writeIO->flags = UpdateFlags::FailIfExists | UpdateFlags::InlineChunk | UpdateFlags::FromBlobClient;
  writeIO->tag = UpdateIOTag{.requestId = RequestId{2}, .channel = {writeChannelId, writeSeqNum}};

  removeIO.next = std::move(writeIO);

  // --- Request envelope ---
  UpdateReq req;
  req.payload = std::move(removeIO);
  req.options.fromClient = false;
  req.options.skipDeduplication = skipDeduplication;
  req.tag = MessageTag{clientId, RequestId{1}, UpdateChannel{removeChannelId, removeSeqNum}};
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);

  return req;
}

class TestBatchUpdateReentry : public UnitTestFabric, public ::testing::Test {
 protected:
  TestBatchUpdateReentry()
      : UnitTestFabric(SystemSetupConfig{
            256 /*chunkSize*/,
            1 /*numChains*/,
            1 /*numReplicas*/,
            1 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    collectSamples();
  }

  void TearDown() override { tearDownStorageSystem(); }

  static std::vector<monitor::Sample> collectSamples() {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    return samples;
  }

  void expectHandleUpdateMetrics(const std::vector<monitor::Sample> &samples,
                                 int64_t total,
                                 status_code_t code = StatusCode::kOK,
                                 int64_t cleanupOps = 2) {
    int64_t recordedTotal = 0;
    int64_t recordedFails = 0;
    int64_t recordedCurrent = 0;
    struct CleanupMetrics {
      int64_t total = 0;
      int64_t current = 0;
      int64_t fails = 0;
      int64_t successes = 0;
    };
    std::map<std::string, CleanupMetrics> cleanup{
        {"op_contexts", {}},
        {"buffer_release", {}},
        {"trace_release", {}},
        {"commit_contexts", {}},
        {"chunk_unlock", {}},
        {"target_replace", {}},
        {"cache_invalidate", {}},
    };
    for (const auto &sample : samples) {
      if (sample.name == "storage.handle_update.total") {
        recordedTotal += sample.number();
      } else if (sample.name == "storage.handle_update.current") {
        recordedCurrent += sample.number();
      } else if (sample.name == "storage.handle_update.fails") {
        recordedFails += sample.number();
        if (sample.number() != 0) {
          auto statusCode = sample.tags.find("statusCode");
          ASSERT_NE(statusCode, sample.tags.end());
          EXPECT_EQ(statusCode->second, StatusCode::toString(code));
        }
      }
      if (sample.name.starts_with("storage.update_cleanup.")) {
        auto tag = sample.tags.find("tag");
        ASSERT_NE(tag, sample.tags.end());
        auto phase = cleanup.find(tag->second);
        ASSERT_NE(phase, cleanup.end()) << "Unexpected cleanup phase: " << tag->second;
        auto &metrics = phase->second;
        if (sample.name == "storage.update_cleanup.total") {
          metrics.total += sample.number();
        } else if (sample.name == "storage.update_cleanup.current") {
          metrics.current += sample.number();
        } else if (sample.name == "storage.update_cleanup.fails") {
          metrics.fails += sample.number();
        } else if (sample.name == "storage.update_cleanup.succ_latency") {
          ASSERT_TRUE(sample.isDistribution());
          metrics.successes += sample.dist().cnt;
          EXPECT_GE(sample.dist().sum, 0);
        } else if (sample.name == "storage.update_cleanup.fail_latency") {
          FAIL() << "Resource cleanup should succeed even when the update fails: " << tag->second;
        }
      }
    }
    EXPECT_EQ(recordedTotal, total);
    EXPECT_EQ(recordedFails, code == StatusCode::kOK ? 0 : total);
    EXPECT_EQ(recordedCurrent, 0);
    // Cleanup is per batch except cache invalidation, which is per doUpdate.
    // The RPC has returned only after these destructors ran, including on the
    // committed-batch fast return and on a local update error. Errors before
    // chunk locking must not claim to have cleaned up resources never acquired.
    for (const auto &[phase, metrics] : cleanup) {
      SCOPED_TRACE(phase);
      auto expected = cleanupOps == 0 ? 0 : total * (phase == "cache_invalidate" ? cleanupOps : 1);
      EXPECT_EQ(metrics.total, expected);
      EXPECT_EQ(metrics.successes, expected);
      EXPECT_EQ(metrics.fails, 0);
      EXPECT_EQ(metrics.current, 0);
    }
  }

  // Asserts the failure code recorded by a top-level recorder after one RPC.
  // SetUp() drains all samples, so only this test's samples are collected here.
  void expectRecorderFails(const std::vector<monitor::Sample> &samples,
                           const std::string &recorder,
                           int64_t total,
                           status_code_t code) {
    const auto failsName = recorder + ".fails";
    int64_t recordedFails = 0;
    for (const auto &sample : samples) {
      if (sample.name != failsName) {
        continue;
      }
      recordedFails += sample.number();
      if (sample.number() != 0) {
        auto statusCode = sample.tags.find("statusCode");
        ASSERT_NE(statusCode, sample.tags.end());
        EXPECT_EQ(statusCode->second, StatusCode::toString(code));
      }
    }
    EXPECT_EQ(recordedFails, total);
  }

  void expectWriteCount(const std::vector<monitor::Sample> &samples,
                        std::string_view name,
                        flat::Uid uid,
                        bool retry,
                        int64_t expected) {
    int64_t count = 0;
    for (const auto &sample : samples) {
      if (sample.name != name) {
        continue;
      }
      auto instance = sample.tags.find("instance");
      ASSERT_NE(instance, sample.tags.end());
      EXPECT_EQ(instance->second, std::to_string(uid.toUnderType()));
      auto tag = sample.tags.find("tag");
      if (retry) {
        ASSERT_NE(tag, sample.tags.end());
        EXPECT_EQ(tag->second, "retry");
      } else {
        EXPECT_EQ(tag, sample.tags.end());
      }
      count += sample.number();
    }
    EXPECT_EQ(count, expected) << name;
  }
};

// Verify that sending the same batch update (REMOVE + WRITE) twice to a single
// storage target succeeds on the first attempt and is handled correctly on
// the second (re-entrant) attempt.  This exercises the committed-update and
// dummy-deletion fast-return paths in handleUpdate.
TEST_F(TestBatchUpdateReentry, SameBatchTwice) {
  auto chainId = firstChainId_;

  // Retrieve chain version from routing info.
  auto routingInfo = copyRoutingInfo();
  auto &chainTable = *routingInfo->getChainTable(kTableId());
  auto &chain = routingInfo->chains[chainTable.chains.front()];
  auto chainVer = chain.chainVersion;

  // Get the single storage server's address for sending update RPCs directly.
  auto serverAddr = storageServers_.front()->groups().front()->addressList().front();

  // Set up a StorageMessenger for sending raw update RPCs.
  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestMsgr"));

  // Prepare chunk IDs and data.
  ChunkId removeChunkId(0x11, 0x01);
  ChunkId writeChunkId(0x12, 0x02);
  std::vector<uint8_t> writeData(27, 0xAB);
  auto clientId = ClientId::random();
  ETag removeExpectedTag{};  // no expected tag for the first time
  ETag writeDesiredTag = "01D7B162577E4AF5";
  ChecksumInfo writeChecksum{ChecksumType::NONE, 0};
  const flat::Uid uid{1001};

  // --- First request: should succeed (creates the chunks). ---
  auto req1 = makeBatchUpdateReq(chainId,
                                 chainVer,
                                 removeChunkId,
                                 writeChunkId,
                                 writeData,
                                 removeExpectedTag,
                                 writeDesiredTag,
                                 256 /*chunkSize*/,
                                 writeChecksum,
                                 clientId,
                                 ChannelId{563},
                                 ChannelSeqNum{1},
                                 ChannelId{31},
                                 ChannelSeqNum{1});
  req1.userInfo.uid = uid;

  auto rsp1 = folly::coro::blockingWait(messenger.update(serverAddr, req1));
  ASSERT_OK(rsp1);
  auto samples = collectSamples();
  expectHandleUpdateMetrics(samples, 1);
  expectWriteCount(samples, "storage.req_update.count", uid, /*retry=*/false, 1);

  // Check all ops in the first batch succeeded and record their commitVer.
  auto *r1Remove = &rsp1->result;
  ASSERT_TRUE(r1Remove->lengthInfo.hasValue()) << "REMOVE op failed";
  auto *r1Write = r1Remove->next.get();
  ASSERT_NE(r1Write, nullptr) << "Missing WRITE result in batch response";
  ASSERT_TRUE(r1Write->lengthInfo.hasValue()) << "WRITE op failed";

  auto removeCommitVer1 = r1Remove->commitVer;
  auto writeCommitVer1 = r1Write->commitVer;

  // --- Second request: identical batch, simulates a retry / re-entry. ---
  auto req2 = makeBatchUpdateReq(chainId,
                                 chainVer,
                                 removeChunkId,
                                 writeChunkId,
                                 writeData,
                                 removeExpectedTag,
                                 writeDesiredTag,
                                 256 /*chunkSize*/,
                                 writeChecksum,
                                 clientId,
                                 ChannelId{563},
                                 ChannelSeqNum{2},
                                 ChannelId{31},
                                 ChannelSeqNum{2});
  req2.userInfo.uid = uid;
  req2.retryCount = 1;

  auto rsp2 = folly::coro::blockingWait(messenger.update(serverAddr, req2));
  ASSERT_OK(rsp2);
  samples = collectSamples();
  expectHandleUpdateMetrics(samples, 1);
  expectWriteCount(samples, "storage.req_update.count", uid, /*retry=*/true, 1);

  // The second batch must also return results for both ops.
  auto *r2Remove = &rsp2->result;
  ASSERT_TRUE(r2Remove->lengthInfo.hasValue()) << "Re-entrant REMOVE op failed";
  auto *r2Write = r2Remove->next.get();
  ASSERT_NE(r2Write, nullptr) << "Missing WRITE result in re-entrant batch response";
  ASSERT_TRUE(r2Write->lengthInfo.hasValue()) << "Re-entrant WRITE op failed";

  // commitVer must be identical across the two attempts: the second attempt
  // observes that all ops were already committed and returns the same versions.
  ASSERT_EQ(removeCommitVer1, r2Remove->commitVer)
      << "REMOVE commitVer mismatch: first=" << removeCommitVer1 << " second=" << r2Remove->commitVer;
  ASSERT_EQ(writeCommitVer1, r2Write->commitVer)
      << "WRITE commitVer mismatch: first=" << writeCommitVer1 << " second=" << r2Write->commitVer;
}

TEST_F(TestBatchUpdateReentry, HandleUpdateErrorIsRpcError) {
  auto routingInfo = copyRoutingInfo();
  auto &chainTable = *routingInfo->getChainTable(kTableId());
  auto &chain = routingInfo->chains[chainTable.chains.front()];
  auto serverAddr = storageServers_.front()->groups().front()->addressList().front();

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestMsgr"));

  std::vector<uint8_t> writeData(27, 0xAB);
  auto req = makeBatchUpdateReq(firstChainId_,
                                chain.chainVersion,
                                ChunkId{},
                                ChunkId(0x12, 0x02),
                                writeData,
                                ETag{},
                                ETag{"01D7B162577E4AF5"},
                                256,
                                ChecksumInfo{ChecksumType::NONE, 0},
                                ClientId::random(),
                                ChannelId{563},
                                ChannelSeqNum{1},
                                ChannelId{31},
                                ChannelSeqNum{1});

  auto rsp = folly::coro::blockingWait(messenger.update(serverAddr, req));
  ASSERT_ERROR(rsp, StatusCode::kInvalidArg);
  expectHandleUpdateMetrics(collectSamples(), 1, StatusCode::kInvalidArg, 0);
}

TEST_F(TestBatchUpdateReentry, HandleUpdateReportsUnderlyingBatchError) {
  auto routingInfo = copyRoutingInfo();
  auto &chainTable = *routingInfo->getChainTable(kTableId());
  auto &chain = routingInfo->chains[chainTable.chains.front()];
  auto serverAddr = storageServers_.front()->groups().front()->addressList().front();

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestMsgr"));

  std::vector<uint8_t> writeData(27, 0xAB);
  auto req = makeBatchUpdateReq(firstChainId_,
                                chain.chainVersion,
                                ChunkId(0x11, 0x01),
                                ChunkId(0x12, 0x02),
                                writeData,
                                ETag{},
                                ETag{"01D7B162577E4AF5"},
                                256,
                                ChecksumInfo{ChecksumType::NONE, 0},
                                ClientId::random(),
                                ChannelId{563},
                                ChannelSeqNum{1},
                                ChannelId{31},
                                ChannelSeqNum{1});
  // REMOVE succeeds locally; WRITE fails its ETag check against a nonexistent chunk.
  // Aborting the batch changes the first result to kAbortedByBatch, which must not
  // hide the second operation's actual error in either the RPC or the recorder.
  req.payload.next->expectedTag = "01D7B162577E4AF5";

  auto rsp = folly::coro::blockingWait(messenger.update(serverAddr, req));
  ASSERT_ERROR(rsp, StorageCode::kChunkMetadataNotFound);
  expectHandleUpdateMetrics(collectSamples(), 1, StorageCode::kChunkMetadataNotFound);

  // Error cleanup must release the chunk locks and partially populated contexts
  // so that a corrected update to the same chunks can complete.
  req.payload.next->expectedTag = ETag{};
  auto retried = folly::coro::blockingWait(messenger.update(serverAddr, req));
  ASSERT_OK(retried);
  ASSERT_OK(retried->result.lengthInfo);
  ASSERT_NE(retried->result.next, nullptr);
  ASSERT_OK(retried->result.next->lengthInfo);
  expectHandleUpdateMetrics(collectSamples(), 1);
}

// The deduplication wrapper reports its own recorder, and must surface the underlying
// batch error rather than the head's kAbortedByBatch.
TEST_F(TestBatchUpdateReentry, ReliableUpdateReportsUnderlyingBatchError) {
  auto routingInfo = copyRoutingInfo();
  auto &chainTable = *routingInfo->getChainTable(kTableId());
  auto &chain = routingInfo->chains[chainTable.chains.front()];
  auto serverAddr = storageServers_.front()->groups().front()->addressList().front();

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestMsgr"));

  std::vector<uint8_t> writeData(27, 0xAB);
  auto req = makeBatchUpdateReq(firstChainId_,
                                chain.chainVersion,
                                ChunkId(0x11, 0x01),
                                ChunkId(0x12, 0x02),
                                writeData,
                                ETag{},
                                ETag{"01D7B162577E4AF5"},
                                256,
                                ChecksumInfo{ChecksumType::NONE, 0},
                                ClientId::random(),
                                ChannelId{563},
                                ChannelSeqNum{1},
                                ChannelId{31},
                                ChannelSeqNum{1},
                                /*skipDeduplication=*/false);
  // REMOVE succeeds locally; WRITE fails its ETag check against a nonexistent chunk.
  req.payload.next->expectedTag = "01D7B162577E4AF5";

  auto rsp = folly::coro::blockingWait(messenger.update(serverAddr, req));
  ASSERT_ERROR(rsp, StorageCode::kChunkMetadataNotFound);
  expectRecorderFails(collectSamples(), "storage.reliable_update", 1, StorageCode::kChunkMetadataNotFound);
}

// A client write returns per-payload results in a successful RPC response. The request
// recorder must expose the first batch error and count each successful write.
TEST_F(TestBatchUpdateReentry, WriteRequestReportsBatchErrorAndSuccessfulPayloadCount) {
  auto routingInfo = copyRoutingInfo();
  auto &chainTable = *routingInfo->getChainTable(kTableId());
  auto &chain = routingInfo->chains[chainTable.chains.front()];
  auto serverAddr = storageServers_.front()->groups().front()->addressList().front();

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestMsgr"));

  std::vector<uint8_t> writeData(27, 0xAB);
  auto makeWriteIO = [&](ChunkId chunkId) {
    UpdateIO io;
    io.offset = 0;
    io.length = writeData.size();
    io.chunkSize = 256;
    io.key.vChainId = {firstChainId_, chain.chainVersion};
    io.key.chunkId = chunkId;
    io.updateType = UpdateType::WRITE;
    io.checksum = ChecksumInfo{ChecksumType::NONE, 0};
    io.inlinebuf.data.assign(writeData.begin(), writeData.end());
    io.desiredTag = "01D7B162577E4AF5";
    io.flags = UpdateFlags::InlineChunk | UpdateFlags::FromBlobClient;
    return io;
  };

  WriteReq req;
  req.userInfo.uid = flat::Uid{1002};
  req.payload = makeWriteIO(ChunkId(0x11, 0x01));
  auto failing = std::make_unique<UpdateIO>(makeWriteIO(ChunkId(0x12, 0x02)));
  failing->expectedTag = "01D7B162577E4AF5";
  req.payload.next = std::move(failing);
  req.tag = MessageTag{ClientId::random(), RequestId{1}, UpdateChannel{ChannelId{1}, ChannelSeqNum{1}}};

  auto rsp = folly::coro::blockingWait(messenger.write(serverAddr, req));
  ASSERT_OK(rsp);
  ASSERT_ERROR(rsp->result.lengthInfo, StorageCode::kAbortedByBatch);
  ASSERT_NE(rsp->result.next, nullptr);
  ASSERT_ERROR(rsp->result.next->lengthInfo, StorageCode::kChunkMetadataNotFound);
  auto samples = collectSamples();
  expectRecorderFails(samples, "storage.req_write", 1, StorageCode::kChunkMetadataNotFound);
  expectWriteCount(samples, "storage.req_write.count", req.userInfo.uid, /*retry=*/false, 0);

  req.payload = makeWriteIO(ChunkId(0x13, 0x03));
  req.payload.next = std::make_unique<UpdateIO>(makeWriteIO(ChunkId(0x14, 0x04)));
  req.tag = MessageTag{ClientId::random(), RequestId{1}, UpdateChannel{ChannelId{1}, ChannelSeqNum{1}}};
  rsp = folly::coro::blockingWait(messenger.write(serverAddr, req));
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NE(rsp->result.next, nullptr);
  ASSERT_OK(rsp->result.next->lengthInfo);
  expectWriteCount(collectSamples(), "storage.req_write.count", req.userInfo.uid, /*retry=*/false, 2);
}

// A failed target lookup must be attributed to the read prepare stage.
TEST_F(TestBatchUpdateReentry, BatchReadPrepareTargetReportsError) {
  auto routingInfo = copyRoutingInfo();
  auto &chainTable = *routingInfo->getChainTable(kTableId());
  auto &chain = routingInfo->chains[chainTable.chains.front()];
  auto serverAddr = storageServers_.front()->groups().front()->addressList().front();

  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestMsgr"));

  BatchReadReq req;
  auto &io = req.payloads.emplace_back();
  io.key.vChainId = {firstChainId_, ChainVer(chain.chainVersion.toUnderType() + 1)};
  io.key.chunkId = ChunkId(0x11, 0x01);
  io.offset = 0;
  io.length = 27;
  req.tag = MessageTag{ClientId::random(), RequestId{1}, UpdateChannel{ChannelId{1}, ChannelSeqNum{1}}};

  auto rsp = folly::coro::blockingWait(messenger.batchRead(serverAddr, req));
  ASSERT_ERROR(rsp, StorageClientCode::kRoutingVersionMismatch);
  expectRecorderFails(collectSamples(), "storage.read_prepare_target", 1, StorageClientCode::kRoutingVersionMismatch);
}

TEST_F(TestBatchUpdateReentry, CleanupCurrentIncludesBlockedCacheEntryDestruction) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  auto &cacheConfig = const_cast<HotChunkCache::Config &>(components.config.hot_chunk_cache());
  cacheConfig.set_cleanup_interval(0_s);
  cacheConfig.set_enable(true);

  auto routingInfo = copyRoutingInfo();
  auto &chainTable = *routingInfo->getChainTable(kTableId());
  auto &chain = routingInfo->chains[chainTable.chains.front()];
  auto serverAddr = storageServers_.front()->groups().front()->addressList().front();
  net::Client::Config messengerConfig;
  client::StorageMessenger messenger(messengerConfig);
  ASSERT_OK(messenger.start("TestMsgr"));

  const ChunkId chunkId(0x11, 0x01);
  UpdateReq req;
  req.payload.key = {{firstChainId_, chain.chainVersion}, chunkId};
  req.payload.updateType = UpdateType::REMOVE;
  req.payload.updateVer = ChunkVer{1};
  req.payload.flags = UpdateFlags::FailIfExists | UpdateFlags::FromBlobClient;
  req.payload.tag = {RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
  req.options.skipDeduplication = true;
  req.tag = {ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};

  struct DestructionGate {
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
  };
  auto gate = std::make_shared<DestructionGate>();
  auto entryDestruction = gate->entered.get_future();
  // Declare the RPC future before the release guard, so assertions always unblock
  // the server before std::future waits for the RPC thread during unwinding.
  std::future<Result<UpdateRsp>> pending;
  auto releaseGuard = folly::makeGuard([&] { gate->release.set_value(); });
  ASSERT_EQ(components.storageTargets.engines().size(), 1);
  // This REMOVE targets a missing chunk. Only the entry destructor is exercised.
  auto identity = components.storageTargets.engines().front()->downgrade_raw_chunk(nullptr);
  components.hotChunkCache.insert(
      HotChunkCache::makeKey(firstChainId_, chunkId),
      HotChunkCache::EntryPtr(new HotChunkCacheEntry({}, std::move(identity)), [gate](const HotChunkCacheEntry *entry) {
        gate->entered.set_value();
        // Bound the artificial stall even if a test failure prevents normal release.
        gate->released.wait_for(std::chrono::seconds(10));
        delete entry;
      }));
  ASSERT_EQ(components.hotChunkCache.totalEntries(), 1);

  pending =
      std::async(std::launch::async, [&] { return folly::coro::blockingWait(messenger.update(serverAddr, req)); });
  ASSERT_EQ(entryDestruction.wait_for(std::chrono::seconds(5)), std::future_status::ready);

  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  int64_t current = 0;
  int64_t completed = 0;
  for (const auto &sample : samples) {
    auto tag = sample.tags.find("tag");
    if (tag == sample.tags.end() || tag->second != "cache_invalidate") continue;
    if (sample.name == "storage.update_cleanup.current") current += sample.number();
    if (sample.name == "storage.update_cleanup.total") completed += sample.number();
    EXPECT_NE(sample.name, "storage.update_cleanup.succ_latency");
    EXPECT_NE(sample.name, "storage.update_cleanup.fail_latency");
  }
  EXPECT_EQ(current, 1);
  EXPECT_EQ(completed, 0);

  gate->release.set_value();
  releaseGuard.dismiss();
  ASSERT_EQ(pending.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  auto rsp = pending.get();
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(components.hotChunkCache.totalEntries(), 0);

  // Check the delayed stage separately: the first collection already consumed
  // other stages, such as target_replace, that finished before this destructor.
  std::vector<monitor::Sample> finished;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, finished, false);
  current = 0;
  completed = 0;
  int64_t latencyCount = 0;
  for (const auto &sample : finished) {
    auto tag = sample.tags.find("tag");
    if (tag == sample.tags.end() || tag->second != "cache_invalidate") continue;
    if (sample.name == "storage.update_cleanup.current") current += sample.number();
    if (sample.name == "storage.update_cleanup.total") completed += sample.number();
    if (sample.name == "storage.update_cleanup.succ_latency") latencyCount += sample.dist().cnt;
    EXPECT_NE(sample.name, "storage.update_cleanup.fail_latency");
  }
  EXPECT_EQ(current, 0);
  EXPECT_EQ(completed, 1);
  EXPECT_EQ(latencyCount, 1);
}

}  // namespace
}  // namespace hf3fs::storage
