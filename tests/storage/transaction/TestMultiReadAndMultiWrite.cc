#include <set>

#include "client/fs/Client.h"
#include "client/storage/TargetSelection.h"
#include "common/serde/Serde.h"
#include "fbs/storage/Common.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"

namespace hf3fs::testing {

namespace {

struct Config {
  SERDE_STRUCT_FIELD(fail_restart, false);
  SERDE_STRUCT_FIELD(num_replicas, 1);

 public:
  static std::string to_string(const ::testing::TestParamInfo<Config> &config) {
    return fmt::format("restart_{}_replicas_{}", config.param.fail_restart, config.param.num_replicas);
  }
};

inline std::ostream &operator<<(std::ostream &os, const Config &config) {
  return os << Config::to_string(::testing::TestParamInfo<Config>(config, 0));
}

}  // namespace

class TestMultiReadAndMultiWriteWithParam : public ::testing::TestWithParam<Config> {};

TEST(TestMultiReadAndMultiWrite, BasicWriteThenRead) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(2);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_impl();
  uint64_t numChunks = 10;

  for (const auto &chainId : cluster.chainIds()) {
    for (uint64_t chunkIdx = 0; chunkIdx < numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(4_KB, chunkIdx);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
      std::string expectedTag;

      for (size_t loop = 0; loop < 3; loop++) {
        std::string desiredTag = "write" + std::to_string(loop);

        XLOGF(INFO, "#{} write to {} on {}", loop, chunkId, chainId);
        auto updateOp = storage_client->createWriteUpdate(chainId,
                                                          chunkId,
                                                          0 /*offset*/,
                                                          chunkData.size() /*length*/,
                                                          128_KB /*chunkSize*/,
                                                          &chunkData[0],
                                                          &ioBuffer,
                                                          {} /*flags*/,
                                                          expectedTag,
                                                          desiredTag);
        auto multiUpdate = storage_client->createMultiUpdateIO({&updateOp, 1});
        folly::coro::blockingWait(storage_client->batchMultiUpdate({&multiUpdate, 1}, {}, {}));
        ASSERT_EQ(chunkData.size(), *updateOp.result.lengthInfo);
        ASSERT_EQ(updateOp.result.etag, desiredTag);
        expectedTag = desiredTag;

        XLOGF(INFO, "#{} read from {} on {}", loop, chunkId, chainId);
        auto readIO = storage_client->createReadIO(chainId,
                                                   chunkId,
                                                   0 /*offset*/,
                                                   chunkData.size() /*length*/,
                                                   &chunkData[0],
                                                   &ioBuffer);
        auto multiRead = storage_client->createMultiReadIO({&readIO, 1});
        folly::coro::blockingWait(storage_client->batchMultiRead({&multiRead, 1}, {}, {}));
        ASSERT_EQ(chunkData.size(), *readIO.result.lengthInfo);
        ASSERT_EQ(readIO.result.etag, expectedTag);
      }
    }
  }

  client->stop();
}

TEST(TestMultiReadAndMultiWrite, DuplicateChunkIds) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(2);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_impl();
  const uint32_t chunkSize = 128_KB;
  const uint32_t dataSize = 64;

  for (const auto &chainId : cluster.chainIds()) {
    auto chunkId = storage::ChunkId(0, 1);
    std::vector chunkIds = {chunkId, chunkId, chunkId};

    std::vector<storage::client::IOBuffer> ioBufs;
    std::vector<std::vector<uint8_t>> chunkData(chunkIds.size());
    std::vector<storage::client::UpdateOp> updateOps;

    for (auto &data : chunkData) {
      data.resize(dataSize, 0);
      auto regRes = storage_client->registerIOBuffer(&data[0], data.size());
      ioBufs.push_back(std::move(*regRes));
    }

    for (size_t chunkIdx = 0; chunkIdx < chunkIds.size(); chunkIdx++) {
      updateOps.push_back(storage_client->createWriteUpdate(chainId,
                                                            chunkIds[chunkIdx],
                                                            0 /*offset*/,
                                                            dataSize /*length*/,
                                                            chunkSize /*chunkSize*/,
                                                            &chunkData[chunkIdx][0],
                                                            &ioBufs[chunkIdx]));
    }

    auto multiUpdate = storage_client->createMultiUpdateIO(updateOps);
    folly::coro::blockingWait(storage_client->batchMultiUpdate({&multiUpdate, 1}, {}, {}));

    for (const auto &op : updateOps) {
      ASSERT_ERROR(op.result.lengthInfo, StorageClientCode::kInvalidArg);
    }
  }

  client->stop();
}

namespace {
// Write `numChunks` chunks with ids ChunkId(1, 0..numChunks) onto `chainId`.
void writeSequentialChunks(storage::client::StorageClientImpl *storage_client,
                           storage::ChainId chainId,
                           uint32_t numChunks,
                           uint32_t chunkSize,
                           uint32_t dataSize) {
  std::vector<storage::client::IOBuffer> ioBufs;
  std::vector<std::vector<uint8_t>> chunkData(numChunks);
  std::vector<storage::client::UpdateOp> updateOps;
  ioBufs.reserve(numChunks);
  updateOps.reserve(numChunks);

  for (auto &data : chunkData) {
    data.resize(dataSize, 0xFF);
    auto regRes = storage_client->registerIOBuffer(&data[0], data.size());
    ASSERT_OK(regRes);
    ioBufs.push_back(std::move(*regRes));
  }

  for (uint32_t i = 0; i < numChunks; i++) {
    updateOps.push_back(storage_client->createWriteUpdate(chainId,
                                                          storage::ChunkId(1, i),
                                                          0 /*offset*/,
                                                          dataSize /*length*/,
                                                          chunkSize /*chunkSize*/,
                                                          &chunkData[i][0],
                                                          &ioBufs[i]));
  }

  auto multiUpdate = storage_client->createMultiUpdateIO(updateOps);
  folly::coro::blockingWait(storage_client->batchMultiUpdate({&multiUpdate, 1}, {}, {}));
  for (const auto &op : updateOps) {
    ASSERT_OK(op.result.lengthInfo);
  }
}
}  // namespace

// A single MultiListChunksOp carrying several disjoint ranges on one chain: verify each range's
// sub-result is populated independently and correctly.
TEST(TestMultiReadAndMultiWrite, MultiListChunksMultipleRanges) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(2);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_impl();

  const uint32_t numChunks = 10;
  const auto chainId = cluster.chainIds().front();
  writeSequentialChunks(storage_client.get(), chainId, numChunks, 128_KB, 64);

  // Two disjoint half-open ranges covering [0,5) and [5,10).
  std::vector<storage::client::ListChunksOp> subOps;
  subOps.push_back(storage_client->createListChunksOp(chainId, storage::ChunkId(1, 0), storage::ChunkId(1, 5), 100));
  subOps.push_back(storage_client->createListChunksOp(chainId, storage::ChunkId(1, 5), storage::ChunkId(1, 10), 100));

  auto multiOp = storage_client->createMultiListChunksOp(subOps);
  folly::coro::blockingWait(storage_client->batchMultiListChunks({&multiOp, 1}, {}));

  ASSERT_OK(multiOp.result.statusCode);
  ASSERT_OK(subOps[0].result.statusCode);
  ASSERT_OK(subOps[1].result.statusCode);
  ASSERT_EQ(subOps[0].result.chunkMetaVec.size(), 5u);
  ASSERT_EQ(subOps[1].result.chunkMetaVec.size(), 5u);

  std::set<storage::ChunkId> seen;
  for (const auto &sub : subOps) {
    for (const auto &meta : sub.result.chunkMetaVec) seen.insert(meta.chunkId);
  }
  ASSERT_EQ(seen.size(), numChunks);
  for (uint32_t i = 0; i < numChunks; i++) {
    ASSERT_TRUE(seen.count(storage::ChunkId(1, i))) << "missing chunk " << i;
  }

  client->stop();
}

// Multiple MultiListChunksOp (one per chain) submitted in a single batchMultiListChunks call:
// verify batching across ops works and each op's ranges are listed correctly.
TEST(TestMultiReadAndMultiWrite, MultiListChunksBatchAcrossChains) {
  ClusterConfig cfg;
  cfg.set_num_storage_servers(2);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_impl();

  const uint32_t numChunks = 8;
  const auto &chainIds = cluster.chainIds();
  for (const auto &chainId : chainIds) {
    writeSequentialChunks(storage_client.get(), chainId, numChunks, 128_KB, 64);
  }

  // One MultiListChunksOp per chain, each with two ranges [0,4) and [4,8). Sub-ops must outlive
  // the call, so keep their storage stable.
  std::vector<std::vector<storage::client::ListChunksOp>> subOpsPerChain;
  std::vector<storage::client::MultiListChunksOp> multiOps;
  subOpsPerChain.reserve(chainIds.size());
  multiOps.reserve(chainIds.size());

  for (const auto &chainId : chainIds) {
    std::vector<storage::client::ListChunksOp> subs;
    subs.push_back(storage_client->createListChunksOp(chainId, storage::ChunkId(1, 0), storage::ChunkId(1, 4), 100));
    subs.push_back(storage_client->createListChunksOp(chainId, storage::ChunkId(1, 4), storage::ChunkId(1, 8), 100));
    subOpsPerChain.push_back(std::move(subs));
  }
  for (auto &subs : subOpsPerChain) {
    multiOps.push_back(storage_client->createMultiListChunksOp(subs));
  }

  folly::coro::blockingWait(storage_client->batchMultiListChunks(multiOps, {}));

  for (size_t c = 0; c < chainIds.size(); c++) {
    SCOPED_TRACE("chain index " + std::to_string(c));
    ASSERT_OK(multiOps[c].result.statusCode);
    auto &subs = subOpsPerChain[c];
    ASSERT_EQ(subs.size(), 2u);
    ASSERT_OK(subs[0].result.statusCode);
    ASSERT_OK(subs[1].result.statusCode);
    ASSERT_EQ(subs[0].result.chunkMetaVec.size() + subs[1].result.chunkMetaVec.size(), numChunks);
  }

  client->stop();
}

TEST_P(TestMultiReadAndMultiWriteWithParam, ConcurrentReadWrite) {
  auto fail_restart = GetParam().fail_restart;
  auto num_replicas = GetParam().num_replicas;

  ClusterConfig cfg;
  cfg.set_num_storage_servers(2 * num_replicas);
  Cluster cluster(cfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable(kChainTableId, 1, num_replicas));
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_impl();
  const uint64_t numChunks = 10;
  const uint32_t chunkSize = 128_KB;
  const uint32_t dataSize = 64;
  ASSERT_GE(dataSize, sizeof(uint64_t));

  // initialize all chunks to zeros
  for (const auto &chainId : cluster.chainIds()) {
    for (uint64_t chunkIdx = 0; chunkIdx < numChunks; chunkIdx++) {
      std::vector<uint8_t> chunkData(dataSize, 0);
      auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
      auto ioBuffer = std::move(*regRes);
      auto chunkId = storage::ChunkId(0, chunkIdx);
      auto updateOp = storage_client->createWriteUpdate(
          chainId,
          chunkId,
          0 /*offset*/,
          chunkData.size() /*length*/,
          chunkSize /*chunkSize*/,
          &chunkData[0],
          chunkId.data().back() % 2 ? nullptr : &ioBuffer,
          chunkId.data().back() % 2 ? storage::UpdateFlags::InlineChunk : storage::UpdateFlags{});
      auto multiUpdate = storage_client->createMultiUpdateIO({&updateOp, 1});
      folly::coro::blockingWait(storage_client->batchMultiUpdate({&multiUpdate, 1}, {}, {}));
      ASSERT_RESULT_EQ(dataSize, updateOp.result.lengthInfo);
      ASSERT_TRUE(!updateOp.result.etag.empty());
    }
  }

  // concurrent reads and updates
  std::atomic<bool> stopWorkers = false;
  std::atomic<uint64_t> successLoops = 0;
  std::vector<std::jthread> backgroundWorkers;

  for (uint64_t workerIdx = 0; workerIdx < 2 * numChunks; workerIdx++) {
    backgroundWorkers.emplace_back([&cluster, &storage_client, &stopWorkers, &successLoops, dataSize, workerIdx]() {
      for (uint64_t loopIdx = workerIdx; !stopWorkers; loopIdx++) {
        for (const auto &chainId : cluster.chainIds()) {
          // read chunks
          auto chunkIdCurr = storage::ChunkId(0, loopIdx % numChunks);
          auto chunkIdNext = storage::ChunkId(0, (loopIdx + 1) % numChunks);
          std::vector chunkIds = {chunkIdCurr, chunkIdNext};

          std::vector<storage::client::ReadIO> readIOs;
          std::vector<storage::client::IOBuffer> ioBufs;
          std::vector<std::vector<uint8_t>> chunkData(chunkIds.size());

          for (auto &data : chunkData) {
            data.resize(dataSize, 0);
            auto regRes = storage_client->registerIOBuffer(&data[0], data.size());
            ioBufs.push_back(std::move(*regRes));
          }

          for (size_t chunkIdx = 0; chunkIdx < chunkIds.size(); chunkIdx++) {
            readIOs.push_back(storage_client->createReadIO(chainId,
                                                           chunkIds[chunkIdx],
                                                           0 /*offset*/,
                                                           dataSize /*length*/,
                                                           &chunkData[chunkIdx][0],
                                                           chunkIdx % 2 ? nullptr : &ioBufs[chunkIdx]));
          }

          auto multiRead = storage_client->createMultiReadIO(readIOs);
          folly::coro::blockingWait(storage_client->batchMultiRead({&multiRead, 1}, {}, {}));
          std::vector<std::string> chunkEtags;

          for (auto &readIO : readIOs) {
            ASSERT_RESULT_EQ(dataSize, readIO.result.lengthInfo);
            chunkEtags.push_back(readIO.result.etag);
          }

          // change values
          int64_t randVal = folly::Random::rand32(10000);
          auto *currVal = reinterpret_cast<int64_t *>(&chunkData[0][0]);
          auto *nextVal = reinterpret_cast<int64_t *>(&chunkData[1][0]);
          XLOGF(INFO, "{}: {} {}: {} rand: {}", chunkIdCurr, *currVal, chunkIdNext, *nextVal, randVal);
          *currVal -= randVal;
          *nextVal += randVal;

          std::vector<storage::client::UpdateOp> updateOps;

          // update chunks
          for (size_t chunkIdx = 0; chunkIdx < chunkIds.size(); chunkIdx++) {
            updateOps.push_back(storage_client->createWriteUpdate(
                chainId,
                chunkIds[chunkIdx],
                0 /*offset*/,
                dataSize /*length*/,
                chunkSize /*chunkSize*/,
                &chunkData[chunkIdx][0],
                chunkIds[chunkIdx].data().back() % 2 ? nullptr : &ioBufs[chunkIdx],
                chunkIds[chunkIdx].data().back() % 2 ? storage::UpdateFlags::InlineChunk : storage::UpdateFlags{},
                chunkEtags[chunkIdx] /*expectedTag*/));
          }

          auto multiUpdate = storage_client->createMultiUpdateIO(updateOps);
          folly::coro::blockingWait(storage_client->batchMultiUpdate({&multiUpdate, 1}, {}, {}));

          for (auto &updateOp : updateOps) {
            if (updateOp.result.lengthInfo) {
              ASSERT_RESULT_EQ(dataSize, updateOp.result.lengthInfo);
            } else {
              switch (updateOp.statusCode()) {
                case StorageClientCode::kChunkETagMismatch:
                case StorageClientCode::kAbortedByBatch:
                  break;
                default:
                  ASSERT_EQ(StatusCode::kOK, updateOp.statusCode());
              }
            }
          }

          bool allSuccess = std::all_of(updateOps.begin(), updateOps.end(), [](const storage::client::UpdateOp &op) {
            return bool(op.result.lengthInfo);
          });

          if (allSuccess) successLoops++;
        }
      }
    });
  }

  for (successLoops = 0; successLoops < 50 * numChunks;) {
    std::this_thread::sleep_for(1_s);
  }

  if (fail_restart) {
    ASSERT_TRUE(cluster.restartStorage(folly::Random::rand32(0, cfg.num_storage_servers())));
    ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
    ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));
  }

  for (successLoops = 0; successLoops < 50 * numChunks;) {
    std::this_thread::sleep_for(1_s);
  }

  stopWorkers = true;
  backgroundWorkers.clear();

  // check if the sum equal to zero
  for (const auto &chainId : cluster.chainIds()) {
    for (auto mode :
         {storage::client::TargetSelectionMode::HeadTarget, storage::client::TargetSelectionMode::TailTarget}) {
      storage::client::ReadOptions readOptions;
      readOptions.targetSelection().set_mode(mode);
      int64_t sumVal = 0;

      for (uint64_t chunkIdx = 0; chunkIdx < numChunks; chunkIdx++) {
        std::vector<uint8_t> chunkData(dataSize, 0);
        auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
        auto ioBuffer = std::move(*regRes);
        auto chunkId = storage::ChunkId(0, chunkIdx);

        auto readIO =
            storage_client->createReadIO(chainId, chunkId, 0 /*offset*/, dataSize /*length*/, &chunkData[0], &ioBuffer);
        folly::coro::blockingWait(storage_client->read(readIO, {}, readOptions));

        ASSERT_RESULT_EQ(dataSize, readIO.result.lengthInfo);
        int64_t currVal = *reinterpret_cast<int64_t *>(&chunkData[0]);
        sumVal += currVal;
        XLOGF(INFO, "chunkId {} currVal {} sumVal {}", chunkId, currVal, sumVal);
      }

      ASSERT_EQ(0, sumVal);
    }
  }

  client->stop();
}

Config no_failure_config = {.fail_restart = false, .num_replicas = 1};
Config restart_one_replica_config = {.fail_restart = true, .num_replicas = 1};
Config restart_two_replicas_config = {.fail_restart = true, .num_replicas = 2};
Config restart_three_replicas_config = {.fail_restart = true, .num_replicas = 3};

INSTANTIATE_TEST_SUITE_P(StorageSubsystem,
                         TestMultiReadAndMultiWriteWithParam,
                         ::testing::Values(no_failure_config,
                                           restart_one_replica_config,
                                           restart_two_replicas_config,
                                           restart_three_replicas_config),
                         Config::to_string);

}  // namespace hf3fs::testing
