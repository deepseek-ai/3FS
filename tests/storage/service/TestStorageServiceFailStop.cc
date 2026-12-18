#include <cerrno>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/net/Client.h"
#include "common/utils/FdWrapper.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

using SystemFailureConfig =
    std::tuple<uint32_t /*numReplicas*/, uint32_t /*failedTargetIndex*/, bool /*useFakeMgmtdClient*/>;

std::string prettyPrintConfig(const testing::TestParamInfo<SystemFailureConfig> &info) {
  return fmt::format("{}of{}failed_fakemgmtd{}",
                     std::get<1>(info.param) + 1,
                     std::get<0>(info.param),
                     std::get<2>(info.param));
}

class TestStorageServiceFailStop : public UnitTestFabric, public ::testing::TestWithParam<SystemFailureConfig> {
 protected:
  TestStorageServiceFailStop()
      : UnitTestFabric(SystemSetupConfig{
            128_KB /*chunkSize*/,
            1 /*numChains*/,
            std::get<0>(GetParam()) /*numReplicas*/,
            std::get<0>(GetParam()) /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
            hf3fs::Path() /*clientConfig*/,
            hf3fs::Path() /*serverConfig*/,
            {} /*storageEndpoints*/,
            0 /*serviceLevel*/,
            0 /*listenPort*/,
            client::StorageClient::ImplementationType::RPC,
            std::get<2>(GetParam()) /*useFakeMgmtdClient*/,
        }),
        failedTargetIndex_(std::get<1>(GetParam())) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
  }

  void TearDown() override { tearDownStorageSystem(); }

  ::testing::AssertionResult stopFailedStorageServer() {
    // A stopped server's port can be reused by another concurrent test with the same chain IDs.
    // Reserve a non-listening port for its stale routing entry until teardown completes.
    failedEndpointSocket_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (!failedEndpointSocket_.valid()) {
      return ::testing::AssertionFailure() << "socket failed: " << errno;
    }
    struct sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(failedEndpointSocket_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
      return ::testing::AssertionFailure() << "bind failed: " << errno;
    }
    socklen_t addressLength = sizeof(address);
    if (::getsockname(failedEndpointSocket_, reinterpret_cast<sockaddr *>(&address), &addressLength) != 0) {
      return ::testing::AssertionFailure() << "getsockname failed: " << errno;
    }
    failedEndpointPort_ = ntohs(address.sin_port);

    const auto nodeId = storageServers_[failedTargetIndex_]->appInfo().nodeId;
    if (!stopAndRemoveStorageServer(failedTargetIndex_)) {
      return ::testing::AssertionFailure() << "failed to stop storage server " << failedTargetIndex_;
    }
    if (!updateRoutingInfo([&](auto &routingInfo) {
          for (auto &group : routingInfo.nodes.at(nodeId).app.serviceGroups) {
            for (auto &endpoint : group.endpoints) endpoint.port = failedEndpointPort_;
          }
        })) {
      return ::testing::AssertionFailure() << "failed to update the stopped server's endpoint";
    }
    return ::testing::AssertionSuccess();
  }

 protected:
  uint32_t failedTargetIndex_;
  FdWrapper failedEndpointSocket_;
  uint16_t failedEndpointPort_ = 0;
};

TEST_P(TestStorageServiceFailStop, FailedEndpointRemainsUnavailable) {
  const auto nodeId = storageServers_[failedTargetIndex_]->appInfo().nodeId;
  ASSERT_TRUE(stopFailedStorageServer());

  const auto &endpoint = rawRoutingInfo_->nodes.at(nodeId).app.serviceGroups.front().endpoints.front();
  struct sockaddr_in address {};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = endpoint.ip;
  address.sin_port = htons(endpoint.port);

  FdWrapper connection(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(connection.valid());
  const auto connectResult = ::connect(connection, reinterpret_cast<sockaddr *>(&address), sizeof(address));
  const auto connectError = errno;
  EXPECT_EQ(connectResult, -1);
  EXPECT_EQ(connectError, ECONNREFUSED);

  FdWrapper listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(listener.valid());
  const int reuseAddress = 1;
  ASSERT_EQ(::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuseAddress, sizeof(reuseAddress)), 0);
  const auto bindResult = ::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address));
  const auto bindError = errno;
  EXPECT_EQ(bindResult, -1);
  EXPECT_EQ(bindError, EADDRINUSE);
}

TEST_P(TestStorageServiceFailStop, FailureUndetected) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  // stop the target
  ASSERT_TRUE(stopFailedStorageServer());

  // write fails after the target stops undetectedly.
  // The head keeps the first attempt in flight (forwarding to the stopped successor), so each
  // client retry fails fast with kResourceBusy until the retry budget runs out.
  clientConfig_.retry().set_max_retry_time(120_s);
  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_TRUE(ioResult.lengthInfo.hasError());
  if (failedTargetIndex_ == 0) {
    switch (ioResult.lengthInfo.error().code()) {
      case StorageClientCode::kCommError:
      case StorageClientCode::kTimeout:
      case StorageClientCode::kConnectTimeout:
        break;
      default:
        ASSERT_TRUE(ioResult.lengthInfo.error().code());
    }
  } else
    ASSERT_EQ(StorageClientCode::kResourceBusy, ioResult.lengthInfo.error().code());
}

TEST_P(TestStorageServiceFailStop, FailureDetectedBeforeWrite) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  // stop the target
  ASSERT_TRUE(stopFailedStorageServer());

  // set the target to offline state
  ASSERT_TRUE(updateRoutingInfo([&](auto &routingInfo) { setTargetOffline(routingInfo, failedTargetIndex_); }));

  // write succeeds after the failure is detected
  if (storageServers_.empty()) clientConfig_.retry().set_max_retry_time(10_s);
  auto ioResult = writeToChunk(chainId, chunkId, chunkData, 0 /*offset*/, chunkData.size());

  if (storageServers_.empty()) {
    // only single replica
    ASSERT_TRUE(ioResult.lengthInfo.hasError());
    ASSERT_EQ(StorageClientCode::kChainUnavailable, ioResult.lengthInfo.error().code());
  } else {
    // multiple replicas
    ASSERT_OK(ioResult.lengthInfo);
    ASSERT_EQ(chunkData.size(), ioResult.lengthInfo.value());
  }
}

TEST_P(TestStorageServiceFailStop, FailureDetectedDuringRetry) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);

  // create write IO
  auto ioBuffer = std::move(*regRes);
  auto writeIO = storageClient_->createWriteIO(chainId,
                                               chunkId,
                                               0 /*offset*/,
                                               chunkData.size() /*length*/,
                                               setupConfig_.chunk_size() /*chunkSize*/,
                                               &chunkData[0],
                                               &ioBuffer);

  // stop the target
  ASSERT_TRUE(stopFailedStorageServer());

  // issue the write request with enough retry budget so the request is still in-flight
  // when we inject the routing update below.
  flat::UserInfo dummyUserInfo{};
  auto options = client::WriteOptions();
  options.retry().set_max_retry_time(30_s);
  auto writeTask = storageClient_->write(writeIO, dummyUserInfo, options).scheduleOn(&requestExe_).start();

  // retry for a short time
  std::this_thread::sleep_for(2000_ms);
  // The result is owned by the running coroutine; only inspect future readiness until it completes.
  EXPECT_FALSE(writeTask.isReady());
  // set the target to offline state
  const bool routingUpdated =
      updateRoutingInfo([&](auto &routingInfo) { setTargetOffline(routingInfo, failedTargetIndex_); });

  // Drain the coroutine before any fatal assertion can destroy its IO and buffer.
  writeTask.wait();
  ASSERT_TRUE(routingUpdated);

  if (storageServers_.empty()) {
    // only single replica
    ASSERT_TRUE(writeIO.result.lengthInfo.hasError());
    ASSERT_EQ(StorageClientCode::kChainUnavailable, writeIO.result.lengthInfo.error().code());
  } else {
    // multiple replicas
    ASSERT_OK(writeIO.result.lengthInfo);
    ASSERT_EQ(chunkData.size(), writeIO.result.lengthInfo.value());

    // read and check chunk data
    std::vector<uint8_t> readData(chunkData.size());
    auto readRes = readFromChunk(chainId, chunkId, readData);
    ASSERT_OK(readRes.lengthInfo);
    ASSERT_EQ(1, readRes.commitVer);
    ASSERT_EQ(1, readRes.updateVer);
    ASSERT_EQ(chunkData.size(), *readRes.lengthInfo);
    ASSERT_EQ(chunkData, readData);
  }
}

TEST_P(TestStorageServiceFailStop, ConcurrentWrites) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  size_t numWriteIOs = 10;
  std::vector<client::WriteIO> writeIOs;

  for (size_t writeIndex = 0; writeIndex < numWriteIOs; writeIndex++) {
    // create write IO
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkData.size() /*length*/,
                                                 setupConfig_.chunk_size() /*chunkSize*/,
                                                 &chunkData[0],
                                                 &ioBuffer);
    writeIOs.push_back(std::move(writeIO));
  }

  // stop the target
  ASSERT_TRUE(stopFailedStorageServer());

  // issue the write request with enough retry budget so requests are still in-flight
  // when we inject the routing update below.
  flat::UserInfo dummyUserInfo{};
  auto options = client::WriteOptions();
  options.retry().set_max_retry_time(30_s);

  std::vector<folly::SemiFuture<folly::Expected<folly::Unit, hf3fs::Status>>> writeTasks;

  for (auto &writeIO : writeIOs) {
    auto writeTask = storageClient_->write(writeIO, dummyUserInfo, options).scheduleOn(&requestExe_).start();
    writeTasks.push_back(std::move(writeTask));
  }

  // retry for a short time
  std::this_thread::sleep_for(1500_ms);
  for (const auto &writeTask : writeTasks) EXPECT_FALSE(writeTask.isReady());

  // set the target to offline state
  const bool routingUpdated =
      updateRoutingInfo([&](auto &routingInfo) { setTargetOffline(routingInfo, failedTargetIndex_); });

  // Drain every coroutine before any fatal assertion can destroy its IO and buffer.
  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(writeTasks)));
  ASSERT_TRUE(routingUpdated);

  if (!storageServers_.empty()) {
    std::set<ChunkVer> updateVersions;
    for (const auto &writeIO : writeIOs) {
      ASSERT_OK(writeIO.result.lengthInfo);
      // check commit version == update version
      ASSERT_EQ(writeIO.result.commitVer, writeIO.result.updateVer);
      // check the update versions are in range [1..numWriteIOs]
      ASSERT_LE(1, writeIO.result.updateVer);
      ASSERT_LE(writeIO.result.updateVer, numWriteIOs);
      updateVersions.insert(writeIO.result.updateVer);
    }
    // check the update versions are unique
    ASSERT_EQ(numWriteIOs, updateVersions.size());
  }

  for (auto &writeIO : writeIOs) {
    if (storageServers_.empty()) {
      // only single replica
      ASSERT_TRUE(writeIO.result.lengthInfo.hasError());
      ASSERT_EQ(StorageClientCode::kChainUnavailable, writeIO.result.lengthInfo.error().code());
    } else {
      // multiple replicas
      ASSERT_OK(writeIO.result.lengthInfo);
      ASSERT_EQ(chunkData.size(), writeIO.result.lengthInfo.value());

      // read and check chunk data
      std::vector<uint8_t> readData(chunkData.size());
      auto readRes = readFromChunk(chainId, chunkId, readData);
      ASSERT_OK(readRes.lengthInfo);
      ASSERT_EQ(numWriteIOs, readRes.commitVer);
      ASSERT_EQ(numWriteIOs, readRes.updateVer);
      ASSERT_EQ(chunkData.size(), *readRes.lengthInfo);
      ASSERT_EQ(chunkData, readData);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(SingleReplica,
                         TestStorageServiceFailStop,
                         ::testing::Combine(::testing::Values(1) /*numReplicas*/,
                                            ::testing::Values(0) /*failedTargetIndex*/,
                                            ::testing::Values(true /*useFakeMgmtdClient*/)),
                         prettyPrintConfig);

INSTANTIATE_TEST_SUITE_P(TwoReplicas,
                         TestStorageServiceFailStop,
                         ::testing::Combine(::testing::Values(2) /*numReplicas*/,
                                            ::testing::Values(0, 1) /*failedTargetIndex*/,
                                            ::testing::Values(true /*useFakeMgmtdClient*/)),
                         prettyPrintConfig);

INSTANTIATE_TEST_SUITE_P(ThreeReplicas,
                         TestStorageServiceFailStop,
                         ::testing::Combine(::testing::Values(3) /*numReplicas*/,
                                            ::testing::Values(0, 1, 2) /*failedTargetIndex*/,
                                            ::testing::Values(true /*useFakeMgmtdClient*/)),
                         prettyPrintConfig);

}  // namespace
}  // namespace hf3fs::storage
