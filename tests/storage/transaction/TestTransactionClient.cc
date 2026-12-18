#include <folly/experimental/coro/Collect.h>

#include "client/fs/Client.h"
#include "client/storage/StorageClientTxn.h"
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

using namespace storage::client::txn;

class TestTransactionClientWithParam : public ::testing::TestWithParam<Config> {};

TEST(TestTransactionClient, BasicWriteThenRead) {
  ClusterConfig clusterCfg;
  clusterCfg.set_num_storage_servers(2);
  client::fs::Client::Config clientCfg;
  clientCfg.storage().set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
  Cluster cluster(clusterCfg, clientCfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_txn();
  uint64_t numChunks = 20;

  auto writeThenRead = [&storage_client](storage::ChainId chainId,
                                         uint64_t chunkIdx,
                                         ExecutionContext &ctx,
                                         Transaction &txn) -> CoTask<void> {
    std::vector<uint8_t> chunkData(4_KB, chunkIdx);
    auto regRes = storage_client->registerIOBuffer(&chunkData[0], chunkData.size());
    auto ioBuffer = std::move(*regRes);
    auto chunkId = storage::ChunkId(chunkIdx, chunkIdx);
    std::string expectedTag;

    for (size_t loopIdx = 0; loopIdx < 5; loopIdx++) {
      std::string desiredTag = "write" + std::to_string(loopIdx);

      XLOGF(INFO, "#{} write to {} on {}", loopIdx, chunkId, chainId);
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
      co_await ctx.multiUpdate({&updateOp, 1});
      CO_ASSERT_EQ(chunkData.size(), *updateOp.result.lengthInfo);
      CO_ASSERT_EQ(desiredTag, updateOp.result.etag);
      expectedTag = updateOp.result.etag;

      XLOGF(INFO, "#{} read from {} on {}", loopIdx, chunkId, chainId);
      auto readIO = storage_client->createReadIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkData.size() /*length*/,
                                                 &chunkData[0],
                                                 &ioBuffer);
      co_await ctx.multiRead({&readIO, 1});
      CO_ASSERT_EQ(chunkData.size(), *readIO.result.lengthInfo);
      CO_ASSERT_EQ(expectedTag, readIO.result.etag);

      XLOGF(INFO, "#{} wait in {}", loopIdx, fmt::ptr(&ctx));
      co_await ctx.wait(folly::coro::sleep(10_ms));

      uint32_t newLen = *readIO.result.lengthInfo / 2;
      auto truncateIO =
          storage_client->createTruncateUpdate(chainId, chunkId, newLen, chunkData.size(), false, {}, expectedTag);
      co_await ctx.multiUpdate({&truncateIO, 1});
      CO_ASSERT_EQ(newLen, *truncateIO.result.lengthInfo);
      expectedTag = truncateIO.result.etag;

      auto readTruncated = storage_client->createReadIO(chainId,
                                                        chunkId,
                                                        0 /*offset*/,
                                                        chunkData.size() /*length*/,
                                                        &chunkData[0],
                                                        nullptr);
      co_await ctx.multiRead({&readTruncated, 1});
      CO_ASSERT_EQ(newLen, *readTruncated.result.lengthInfo);
      CO_ASSERT_EQ(expectedTag, readTruncated.result.etag);
    }

    auto removeIO = storage_client->createRemoveUpdate(chainId, chunkId, {}, expectedTag);
    co_await ctx.multiUpdate({&removeIO, 1});
    CO_ASSERT_TRUE(removeIO.result.lengthInfo);

    auto readRemoved =
        storage_client->createReadIO(chainId, chunkId, 0 /*offset*/, chunkData.size() /*length*/, nullptr, nullptr);
    co_await ctx.multiRead({&readRemoved, 1});
    CO_ASSERT_EQ(StorageClientCode::kChunkNotFound, readRemoved.statusCode());
  };

  std::vector<Transaction> transactions;

  for (const auto &chainId : cluster.chainIds()) {
    for (uint64_t chunkIdx = 0; chunkIdx < numChunks; chunkIdx++) {
      transactions.push_back(storage_client->createTransaction(
          [chainId, chunkIdx, writeThenRead](ExecutionContext &ctx, Transaction &txn) -> CoTryTask<void> {
            co_await writeThenRead(chainId, chunkIdx, ctx, txn);
            co_return Void{};
          }));
    }
  }

  folly::coro::blockingWait(storage_client->batchTransaction(transactions, flat::UserInfo{}));
  for (const auto &txn : transactions) ASSERT_TRUE(txn.status());

  client->stop();
}

TEST(TestTransactionClient, WaitOnlyTransactions) {
  ClusterConfig clusterCfg;
  clusterCfg.set_num_storage_servers(2);
  client::fs::Client::Config clientCfg;
  clientCfg.storage().set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
  Cluster cluster(clusterCfg, clientCfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_txn();
  uint64_t numWorkers = 32;
  folly::fibers::Semaphore semaphore(numWorkers / 2);

  auto workerFunc = [&semaphore](uint64_t workerIdx, ExecutionContext &ctx, Transaction &txn) -> CoTask<void> {
    for (size_t loopIdx = 0; loopIdx < 100; loopIdx++) {
      XLOGF(INFO, "#{}.{} wait semaphore in {}", workerIdx, loopIdx, fmt::ptr(&ctx));
      co_await ctx.wait(semaphore.co_wait());

      auto duration = std::chrono::milliseconds(folly::Random::rand32(0, 10));
      XLOGF(INFO, "#{}.{} wait {} ms in {}", workerIdx, loopIdx, duration, fmt::ptr(&ctx));
      co_await ctx.wait(folly::coro::sleep(duration));

      semaphore.signal();
    }
  };

  std::vector<Transaction> transactions;

  for (uint64_t workerIdx = 0; workerIdx < numWorkers; workerIdx++) {
    transactions.push_back(storage_client->createTransaction(
        [workerIdx, workerFunc](ExecutionContext &ctx, Transaction &txn) -> CoTryTask<void> {
          co_await workerFunc(workerIdx, ctx, txn);
          co_return Void{};
        }));
  }

  folly::coro::blockingWait(storage_client->batchTransaction(transactions, flat::UserInfo{}));
  for (const auto &txn : transactions) ASSERT_TRUE(txn.status());

  client->stop();
}

TEST(TestTransactionClient, ConflictUpdatesToChunks) {
  ClusterConfig clusterCfg;
  clusterCfg.set_num_storage_servers(2);
  client::fs::Client::Config clientCfg;
  clientCfg.storage().set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
  Cluster cluster(clusterCfg, clientCfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_txn();
  uint64_t numChunks = 3;

  auto writeToChunks = [&storage_client, numChunks](storage::ChainId chainId,
                                                    uint64_t workerIdx,
                                                    ExecutionContext &ctx,
                                                    Transaction &txn) -> CoTask<void> {
    const uint32_t chunkSize = 128_KB;
    const uint32_t dataSize = 4_KB;

    std::vector<storage::client::IOBuffer> ioBufs;
    std::vector<std::vector<uint8_t>> chunkData(numChunks);

    for (auto &data : chunkData) {
      data.resize(dataSize, 0);
      auto regRes = storage_client->registerIOBuffer(&data[0], data.size());
      ioBufs.push_back(std::move(*regRes));
    }

    {
      // invalid update ops to the same chunk
      std::vector<storage::client::UpdateOp> updateOps;

      for (size_t chunkIdx = 0; chunkIdx < numChunks; chunkIdx++) {
        updateOps.push_back(storage_client->createWriteUpdate(chainId,
                                                              storage::ChunkId(0, 1),
                                                              0 /*offset*/,
                                                              dataSize /*length*/,
                                                              chunkSize /*chunkSize*/,
                                                              &chunkData[chunkIdx][0],
                                                              &ioBufs[chunkIdx]));
      }

      co_await ctx.multiUpdate(updateOps);
      for (auto &op : updateOps) {
        CO_ASSERT_EQ(StorageClientCode::kInvalidArg, op.statusCode());
      }
    }

    XLOGF(INFO, "#{} long wait in {}", workerIdx, fmt::ptr(&ctx));
    co_await ctx.wait(folly::coro::sleep(100_ms));
    co_await ctx.wait(folly::coro::sleep(100_ms));

    {
      // update ops likely to conflict with other workers
      std::vector<std::string> expectedTags(numChunks);
      std::vector<std::string> desiredTags(numChunks);
      int successLoops = 0;

      for (size_t loopIdx = 0; successLoops < 10; loopIdx++) {
        std::vector<storage::client::UpdateOp> updateOps;
        for (size_t chunkIdx = 0; chunkIdx < numChunks; chunkIdx++) {
          desiredTags[chunkIdx] = fmt::format("write #{} to chunk {}", loopIdx, chunkIdx);
          updateOps.push_back(storage_client->createWriteUpdate(chainId,
                                                                storage::ChunkId(0, chunkIdx),
                                                                0 /*offset*/,
                                                                dataSize /*length*/,
                                                                chunkSize /*chunkSize*/,
                                                                &chunkData[chunkIdx][0],
                                                                &ioBufs[chunkIdx],
                                                                {} /*flags*/,
                                                                expectedTags[chunkIdx],
                                                                desiredTags[chunkIdx]));
        }

        auto duration = std::chrono::milliseconds(folly::Random::rand32(0, 10));
        XLOGF(INFO, "#{}.{} wait {} ms in {}", workerIdx, loopIdx, duration, fmt::ptr(&ctx));
        co_await ctx.wait(folly::coro::sleep(duration));

        co_await ctx.multiUpdate(updateOps);
        uint64_t successChunks = 0;

        for (size_t chunkIdx = 0; chunkIdx < numChunks; chunkIdx++) {
          auto &op = updateOps[chunkIdx];

          if (op.result.etag.empty()) {
            XLOGF(INFO,
                  "#{}.{} latest etag of chunk #{} is empty, status: {}",
                  workerIdx,
                  loopIdx,
                  chunkIdx,
                  op.status());
            expectedTags[chunkIdx] = desiredTags[chunkIdx];
          } else {
            XLOGF(INFO,
                  "#{}.{} latest etag of chunk #{}: {}, status: {}",
                  workerIdx,
                  loopIdx,
                  chunkIdx,
                  op.result.etag,
                  op.status());
            expectedTags[chunkIdx] = op.result.etag;
          }

          if (op.success()) {
            XLOGF(INFO, "#{}.{} updated chunk #{}", workerIdx, loopIdx, chunkIdx);
            successChunks++;
          }
        }

        if (successChunks == numChunks)
          successLoops++;
        else
          CO_ASSERT_EQ(0, successChunks);
      }
    }
  };

  std::vector<Transaction> transactions;

  for (const auto &chainId : cluster.chainIds()) {
    for (uint64_t workerIdx = 0; workerIdx < 10 * numChunks; workerIdx++) {
      transactions.push_back(storage_client->createTransaction(
          [chainId, workerIdx, writeToChunks](ExecutionContext &ctx, Transaction &txn) -> CoTryTask<void> {
            co_await writeToChunks(chainId, workerIdx, ctx, txn);
            co_return Void{};
          }));
    }
  }

  folly::coro::blockingWait(storage_client->batchTransaction(transactions, flat::UserInfo{}));
  for (const auto &txn : transactions) ASSERT_TRUE(txn.status());

  client->stop();
}

TEST_P(TestTransactionClientWithParam, ConcurrentReadWrite) {
  auto fail_restart = GetParam().fail_restart;
  auto num_replicas = GetParam().num_replicas;

  ClusterConfig clusterCfg;
  clusterCfg.set_num_storage_servers(2 * num_replicas);
  client::fs::Client::Config clientCfg;
  clientCfg.storage().set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
  Cluster cluster(clusterCfg, clientCfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable(kChainTableId, 1, num_replicas));
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_txn();
  const uint64_t numChunks = 20;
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
      ASSERT_EQ(dataSize, *updateOp.result.lengthInfo);
      ASSERT_TRUE(!updateOp.result.etag.empty());
    }
  }

  // concurrent reads and updates
  std::atomic<bool> stopWorkers = false;
  std::atomic<uint64_t> successLoops = 0;
  std::atomic<uint64_t> fastRetries = 0;
  std::vector<std::jthread> backgroundWorkers;

  auto concurrentReadWrite = [&storage_client, &stopWorkers, &successLoops, &fastRetries, dataSize](
                                 storage::ChainId chainId,
                                 uint64_t workerIdx,
                                 ExecutionContext &ctx,
                                 Transaction &txn) -> CoTryTask<void> {
    for (uint64_t loopIdx = workerIdx; !stopWorkers; loopIdx++) {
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

      {
        auto duration = std::chrono::milliseconds(folly::Random::rand32(0, 10));
        XLOGF(INFO, "#{}.{} wait {} ms in {}", workerIdx, loopIdx, duration, fmt::ptr(&ctx));
        co_await ctx.wait(folly::coro::sleep(duration));
      }

      XLOGF(INFO, "#{}.{} read chunks on {}: {} {}", workerIdx, loopIdx, chainId, chunkIdCurr, chunkIdNext);
      co_await ctx.multiRead(readIOs, true /*failFastIfChainUnavailable*/);
      std::vector<std::string> chunkEtags;

      for (auto &readIO : readIOs) {
        if (readIO.chainUnavailable()) {
          fastRetries++;
          XLOGF(ERR, "#{}.{} read chunk {} failed: {}", workerIdx, loopIdx, readIO.chunkId, readIO.status());
          co_return makeError(StorageClientCode::kTxnFastRetry);
        }

        chunkEtags.push_back(readIO.result.etag);
      }

      int64_t randVal = folly::Random::rand32(10000);
      auto *currVal = reinterpret_cast<int64_t *>(&chunkData[0][0]);
      auto *nextVal = reinterpret_cast<int64_t *>(&chunkData[1][0]);
      XLOGF(INFO,
            "#{}.{} chunk values: {}: {} {}: {} rand: {}",
            workerIdx,
            loopIdx,
            chunkIdCurr,
            *currVal,
            chunkIdNext,
            *nextVal,
            randVal);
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

      auto duration = std::chrono::milliseconds(folly::Random::rand32(0, 10));
      XLOGF(INFO, "#{}.{} wait {} ms in {}", workerIdx, loopIdx, duration, fmt::ptr(&ctx));
      co_await ctx.wait(folly::coro::sleep(duration));

      XLOGF(INFO, "#{}.{} update chunks on {}: {} {}", workerIdx, loopIdx, chainId, chunkIdCurr, chunkIdNext);
      co_await ctx.multiUpdate(updateOps, true /*failFastIfChainUnavailable*/);

      for (auto &updateOp : updateOps) {
        if (updateOp.chainUnavailable()) {
          fastRetries++;
          XLOGF(ERR, "#{}.{} write chunk {} failed: {}", workerIdx, loopIdx, updateOp.chunkId, updateOp.status());
          co_return makeError(StorageClientCode::kTxnFastRetry);
        }
        if (updateOp.result.lengthInfo) {
          XLOGF_IF(FATAL,
                   dataSize != *updateOp.result.lengthInfo,
                   "dataSize {} != *updateOp.result.lengthInfo {}",
                   dataSize,
                   *updateOp.result.lengthInfo);
        } else {
          switch (updateOp.statusCode()) {
            case StorageClientCode::kChunkETagMismatch:
            case StorageClientCode::kAbortedByBatch:
              break;
            default:
              XLOGF(FATAL, "Unexpected status: {}", updateOp.status());
          }
        }
      }

      successLoops++;
    }

    co_return Void{};
  };

  for (uint64_t workerIdx = 0; workerIdx < 2 * numChunks; workerIdx++) {
    backgroundWorkers.emplace_back([&cluster, &storage_client, concurrentReadWrite, workerIdx]() {
      std::vector<Transaction> transactions;

      for (const auto &chainId : cluster.chainIds()) {
        transactions.push_back(storage_client->createTransaction(
            [chainId, workerIdx, concurrentReadWrite](ExecutionContext &ctx, Transaction &txn) -> CoTryTask<void> {
              return concurrentReadWrite(chainId, workerIdx, ctx, txn);
            }));
      }

      folly::coro::blockingWait(storage_client->batchTransaction(transactions, flat::UserInfo{}));
      for (const auto &txn : transactions) ASSERT_TRUE(txn.status());
    });
  }

  for (successLoops = 0; successLoops < 50 * numChunks;) {
    std::this_thread::sleep_for(1_s);
  }

  if (fail_restart) {
    auto nodeId = cluster.stopStorage(folly::Random::rand32(0, clusterCfg.num_storage_servers()));
    ASSERT_TRUE(nodeId);
    ASSERT_TRUE(cluster.waitStorageNodeStatus(std::vector{*nodeId}, flat::NodeStatus::HEARTBEAT_FAILED));
    while (num_replicas == 1 && fastRetries < 2 * numChunks) std::this_thread::sleep_for(1_s);
    ASSERT_TRUE(cluster.restartStorage(*nodeId));
    ASSERT_TRUE(cluster.waitStorageNodeStatus(std::vector{*nodeId}));
  }

  for (successLoops = 0; successLoops < 50 * numChunks;) {
    std::this_thread::sleep_for(1_s);
  }

  stopWorkers = true;
  backgroundWorkers.clear();

  if (fail_restart && num_replicas == 1) {
    ASSERT_GT(fastRetries, 0);
  }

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
        folly::coro::blockingWait(storage_client->read(readIO, {}, {}));

        ASSERT_EQ(dataSize, *readIO.result.lengthInfo);
        int64_t currVal = *reinterpret_cast<int64_t *>(&chunkData[0]);
        sumVal += currVal;
        XLOGF(INFO, "chunkId {} currVal {} sumVal {}", chunkId, currVal, sumVal);
      }

      ASSERT_EQ(0, sumVal);
    }
  }

  client->stop();
}

TEST(TestTransactionClient, WriteWithAccessTimestamp) {
  ClusterConfig clusterCfg;
  clusterCfg.set_num_storage_servers(2);
  client::fs::Client::Config clientCfg;
  clientCfg.storage().set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
  Cluster cluster(clusterCfg, clientCfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_txn();

  auto makeTs = [](uint32_t primary, uint32_t secondary) -> storage::AccessTimestamp {
    return storage::AccessTimestamp{(static_cast<uint64_t>(primary) << 32) | secondary};
  };

  auto chainId = cluster.chainIds().front();

  auto testAccessTimestamp = [&storage_client, &makeTs, chainId](ExecutionContext &ctx,
                                                                 Transaction &txn) -> CoTask<void> {
    const uint32_t dataSize = 4_KB;
    const uint32_t chunkSize = 128_KB;
    std::vector<uint8_t> data(dataSize, 0x42);
    auto regRes = storage_client->registerIOBuffer(&data[0], data.size());
    auto ioBuffer = std::move(*regRes);
    auto chunkId = storage::ChunkId(0, 100);

    std::string etag;

    // Write with explicit accessTimestamp.
    {
      auto initTs = makeTs(1000, 2000);
      auto writeOp = storage_client->createWriteUpdate(chainId,
                                                       chunkId,
                                                       0,
                                                       dataSize,
                                                       chunkSize,
                                                       &data[0],
                                                       &ioBuffer,
                                                       {} /*flags*/,
                                                       "" /*expectedTag*/,
                                                       "tag1" /*desiredTag*/,
                                                       std::nullopt /*checksum*/,
                                                       0 /*maxAccessTimestamp*/,
                                                       initTs);
      co_await ctx.multiUpdate({&writeOp, 1});
      CO_ASSERT_TRUE(writeOp.success());
      CO_ASSERT_EQ(initTs, writeOp.result.accessTimestamp);
      etag = writeOp.result.etag;
    }

    // Read back and verify accessTimestamp is preserved.
    {
      auto initTs = makeTs(1000, 2000);
      auto readIO = storage_client->createReadIO(chainId, chunkId, 0, dataSize, &data[0], &ioBuffer);
      co_await ctx.multiRead({&readIO, 1});
      CO_ASSERT_TRUE(readIO.success());
      CO_ASSERT_EQ(initTs, readIO.result.accessTimestamp);
    }

    // Overwrite with a newer (larger) accessTimestamp — should update.
    {
      auto highTs = makeTs(3000, 4000);
      auto writeOp = storage_client->createWriteUpdate(chainId,
                                                       chunkId,
                                                       0,
                                                       dataSize,
                                                       chunkSize,
                                                       &data[0],
                                                       &ioBuffer,
                                                       {} /*flags*/,
                                                       etag,
                                                       "tag2",
                                                       std::nullopt,
                                                       0,
                                                       highTs);
      co_await ctx.multiUpdate({&writeOp, 1});
      CO_ASSERT_TRUE(writeOp.success());
      CO_ASSERT_EQ(highTs, writeOp.result.accessTimestamp);
      etag = writeOp.result.etag;
    }

    // Overwrite with a mixed accessTimestamp — component_max keeps the higher component.
    {
      auto mixedTs = makeTs(2000, 5000);  // primary < highTs.primary, secondary > highTs.secondary
      auto writeOp = storage_client->createWriteUpdate(chainId,
                                                       chunkId,
                                                       0,
                                                       dataSize,
                                                       chunkSize,
                                                       &data[0],
                                                       &ioBuffer,
                                                       {} /*flags*/,
                                                       etag,
                                                       "tag3",
                                                       std::nullopt,
                                                       0,
                                                       mixedTs);
      co_await ctx.multiUpdate({&writeOp, 1});
      CO_ASSERT_TRUE(writeOp.success());
      // component_max: primary = max(3000, 2000) = 3000, secondary = max(4000, 5000) = 5000
      auto mergedTs = makeTs(3000, 5000);
      CO_ASSERT_EQ(mergedTs, writeOp.result.accessTimestamp);
      etag = writeOp.result.etag;
    }

    // Read back and verify the component_max result.
    {
      auto mergedTs = makeTs(3000, 5000);
      auto readIO = storage_client->createReadIO(chainId, chunkId, 0, dataSize, &data[0], &ioBuffer);
      co_await ctx.multiRead({&readIO, 1});
      CO_ASSERT_TRUE(readIO.success());
      CO_ASSERT_EQ(mergedTs, readIO.result.accessTimestamp);
    }

    // Write with default accessTimestamp (zero) — engine uses wall-clock time.
    {
      auto writeOp = storage_client->createWriteUpdate(chainId,
                                                       chunkId,
                                                       0,
                                                       dataSize,
                                                       chunkSize,
                                                       &data[0],
                                                       &ioBuffer,
                                                       {} /*flags*/,
                                                       etag,
                                                       "tag4");
      co_await ctx.multiUpdate({&writeOp, 1});
      CO_ASSERT_TRUE(writeOp.success());
      // Wall-clock time should be much larger than our synthetic timestamps.
      CO_ASSERT_TRUE(writeOp.result.accessTimestamp.primaryTs() > 5000);
      etag = writeOp.result.etag;
    }

    // Truncate with explicit accessTimestamp.
    {
      auto truncTs = makeTs(99999, 99999);
      auto truncOp = storage_client->createTruncateUpdate(chainId,
                                                          chunkId,
                                                          dataSize / 2,
                                                          chunkSize,
                                                          false,
                                                          {},
                                                          etag,
                                                          "",
                                                          0 /*maxAccessTimestamp*/,
                                                          truncTs);
      co_await ctx.multiUpdate({&truncOp, 1});
      CO_ASSERT_TRUE(truncOp.success());
      // component_max with previous wall-clock time — truncTs components should win since they're large.
      CO_ASSERT_TRUE(truncOp.result.accessTimestamp.primaryTs() >= 99999);
      CO_ASSERT_TRUE(truncOp.result.accessTimestamp.secondaryTs() >= 99999);
      etag = truncOp.result.etag;
    }

    // Cleanup.
    {
      auto removeOp = storage_client->createRemoveUpdate(chainId, chunkId, {}, etag);
      co_await ctx.multiUpdate({&removeOp, 1});
      CO_ASSERT_TRUE(removeOp.success());
    }
  };

  std::vector<Transaction> transactions;
  transactions.push_back(storage_client->createTransaction(
      [testAccessTimestamp](ExecutionContext &ctx, Transaction &txn) -> CoTryTask<void> {
        co_await testAccessTimestamp(ctx, txn);
        co_return Void{};
      }));

  folly::coro::blockingWait(storage_client->batchTransaction(transactions, flat::UserInfo{}));
  for (const auto &txn : transactions) ASSERT_TRUE(txn.status());

  client->stop();
}

// Exercises every ExecutionContext primitive (batchUpdate/batchRead spans, multiRead,
// multiUpdate, wait, concurrent submissions from sub-coroutines) in a single-transaction
// batch, plus a forced retry that re-runs the UDF on a fresh context. Run once with
// direct_single_transaction=true (DirectExecutionContext) and once with =false (the
// collector path kill-switch fallback), so both stay covered regardless of the default.
void runSingleTransactionTest(bool directDispatch) {
  ClusterConfig clusterCfg;
  clusterCfg.set_num_storage_servers(2);
  client::fs::Client::Config clientCfg;
  clientCfg.storage().set_implementation_type(storage::client::StorageClient::ImplementationType::Txn);
  clientCfg.storage().set_direct_single_transaction(directDispatch);
  Cluster cluster(clusterCfg, clientCfg);
  ASSERT_OK(cluster.start());

  ASSERT_TRUE(cluster.waitStorageNodeStatus(cluster.nodeIds()));
  ASSERT_OK(cluster.createTargetsAndChainTable());
  ASSERT_TRUE(cluster.waitStorageTargetStatus(cluster.targetIds()));

  auto client = cluster.createFsClient();
  auto storage_client = client->storage_client_txn();
  auto chainId = cluster.chainIds().front();

  const uint32_t chunkSize = 128_KB;
  const uint32_t dataSize = 4_KB;
  const size_t numChunks = 3;
  std::atomic<int> attempts = 0;

  auto runOps = [&](ExecutionContext &ctx, int attempt) -> CoTask<void> {
    std::vector<std::vector<uint8_t>> chunkData(numChunks);
    std::vector<storage::client::IOBuffer> ioBufs;
    for (auto &data : chunkData) {
      data.resize(dataSize, 0xAB);
      auto regRes = storage_client->registerIOBuffer(&data[0], data.size());
      ioBufs.push_back(std::move(*regRes));
    }

    // span batchUpdate: one submission, per-op dispatch
    std::vector<storage::client::UpdateOp> writes;
    for (size_t i = 0; i < numChunks; i++) {
      writes.push_back(storage_client->createWriteUpdate(chainId,
                                                         storage::ChunkId(0, i),
                                                         0 /*offset*/,
                                                         dataSize /*length*/,
                                                         chunkSize /*chunkSize*/,
                                                         &chunkData[i][0],
                                                         &ioBufs[i],
                                                         {} /*flags*/,
                                                         "" /*expectedTag*/,
                                                         fmt::format("attempt-{}-{}", attempt, i)));
    }
    co_await ctx.batchUpdate(writes, true /*failFastIfChainUnavailable*/);
    for (auto &op : writes) {
      CO_ASSERT_TRUE(op.success());
    }

    // span batchRead
    std::vector<storage::client::ReadIO> reads;
    for (size_t i = 0; i < numChunks; i++) {
      reads.push_back(storage_client->createReadIO(chainId,
                                                   storage::ChunkId(0, i),
                                                   0 /*offset*/,
                                                   dataSize /*length*/,
                                                   &chunkData[i][0],
                                                   &ioBufs[i]));
    }
    co_await ctx.batchRead(reads, true /*failFastIfChainUnavailable*/);
    for (size_t i = 0; i < numChunks; i++) {
      CO_ASSERT_TRUE(reads[i].success());
      CO_ASSERT_EQ(dataSize, *reads[i].result.lengthInfo);
      CO_ASSERT_EQ(writes[i].result.etag, reads[i].result.etag);
    }

    // wait() passthrough
    co_await ctx.wait(folly::coro::sleep(1_ms));

    // concurrent submissions from sub-coroutines of the same transaction
    auto read0 =
        storage_client->createReadIO(chainId, storage::ChunkId(0, 0), 0, dataSize, &chunkData[0][0], &ioBufs[0]);
    auto read1 =
        storage_client->createReadIO(chainId, storage::ChunkId(0, 1), 0, dataSize, &chunkData[1][0], &ioBufs[1]);
    std::vector<CoTask<void>> tasks;
    tasks.push_back(ctx.multiRead({&read0, 1}));
    tasks.push_back(ctx.multiRead({&read1, 1}));
    co_await folly::coro::collectAllRange(std::move(tasks));
    CO_ASSERT_TRUE(read0.success());
    CO_ASSERT_TRUE(read1.success());

    // per-IO error propagation
    auto missing = storage_client->createReadIO(chainId, storage::ChunkId(7, 7), 0, dataSize, nullptr, nullptr);
    co_await ctx.multiRead({&missing, 1});
    CO_ASSERT_EQ(StorageClientCode::kChunkNotFound, missing.statusCode());

    if (attempt == 1) co_return;  // first attempt stops here and returns kTxnWaitAndRetry below

    // multiUpdate: remove all chunks in one MultiUpdateIO
    std::vector<storage::client::UpdateOp> removes;
    for (size_t i = 0; i < numChunks; i++) {
      removes.push_back(storage_client->createRemoveUpdate(chainId, storage::ChunkId(0, i), {}, writes[i].result.etag));
    }
    co_await ctx.multiUpdate(removes);
    for (auto &op : removes) {
      CO_ASSERT_TRUE(op.success());
    }
  };

  std::vector<Transaction> transactions;
  transactions.push_back(
      storage_client->createTransaction([&](ExecutionContext &ctx, Transaction &) -> CoTryTask<void> {
        auto attempt = ++attempts;
        co_await runOps(ctx, attempt);
        if (attempt == 1) {
          co_return makeError(StorageClientCode::kTxnWaitAndRetry, "inject retry");
        }
        co_return Void{};
      }));

  TransactionOptions txnOptions;
  txnOptions.retry().set_init_wait_time(10_ms);
  txnOptions.retry().set_max_wait_time(100_ms);
  txnOptions.retry().set_max_retry_time(10_s);
  folly::coro::blockingWait(storage_client->batchTransaction(transactions, flat::UserInfo{}, txnOptions));

  ASSERT_TRUE(transactions[0].status());
  ASSERT_EQ(2, attempts.load());

  client->stop();
}

TEST(TestTransactionClient, SingleTransactionDirectDispatch) { runSingleTransactionTest(true); }

TEST(TestTransactionClient, SingleTransactionViaCollector) { runSingleTransactionTest(false); }

Config no_failure_config = {.fail_restart = false, .num_replicas = 1};
Config restart_one_replica_config = {.fail_restart = true, .num_replicas = 1};
Config restart_two_replicas_config = {.fail_restart = true, .num_replicas = 2};
Config restart_three_replicas_config = {.fail_restart = true, .num_replicas = 3};

INSTANTIATE_TEST_SUITE_P(StorageSubsystem,
                         TestTransactionClientWithParam,
                         ::testing::Values(no_failure_config,
                                           restart_one_replica_config,
                                           restart_two_replicas_config,
                                           restart_three_replicas_config),
                         Config::to_string);

}  // namespace hf3fs::testing
