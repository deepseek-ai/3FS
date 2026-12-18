#include <algorithm>
#include <cstring>
#include <folly/experimental/coro/BlockingWait.h>
#include <thread>

#include "client/storage/StorageMessenger.h"
#include "common/monitor/Monitor.h"
#include "common/net/RDMAControl.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

class TestReadRDMAAdmission : public UnitTestFabric, public ::testing::Test {
 protected:
  TestReadRDMAAdmission()
      : UnitTestFabric(SystemSetupConfig{4_KB, 1, 1, 1, {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    serverConfigs_.front().verify_worker().set_enable_verify(false);
    ASSERT_OK(StorageServerHelper::components(*storageServers_.front()).verifyWorker.stopAndJoin());

    const ChunkId chunk(1, 1);
    std::vector<uint8_t> data(4_KB, kDataByte);
    ASSERT_OK(writeToChunk(firstChainId_, chunk, data).lengthInfo);
    buffer_ = net::RDMABuf::allocate(data.size());
    ASSERT_TRUE(buffer_.valid());
    std::memset(buffer_.ptr(), 0, buffer_.size());
    auto &io = read_.payloads.emplace_back();
    io.key = {{firstChainId_, kInitChainVer()}, chunk};
    io.rdmabuf = buffer_.toRemoteBuf();
    io.length = data.size();
  }

  void TearDown() override { tearDownStorageSystem(); }

  void expectBuffer(uint8_t byte) {
    EXPECT_TRUE(
        std::all_of(buffer_.ptr(), buffer_.ptr() + buffer_.size(), [byte](uint8_t value) { return value == byte; }));
  }

  net::AddressList addresses() const { return {storageServers_.front()->groups().front()->addressList().front()}; }

  static constexpr uint8_t kDataByte = 0x74;
  BatchReadReq read_;
  net::RDMABuf buffer_;
};

TEST_F(TestReadRDMAAdmission, LegacyStoragePushSharesReceiverAdmissionAndRetainsTimeoutFallback) {
  folly::test::TemporaryDirectory directory;
  net::Client::Config config;
  config.set_default_timeout(5_s);
  config.rdma_control().set_enable_node_shared(true);
  config.rdma_control().set_node_shared_directory(Path{directory.path().string()});
  config.rdma_control().set_max_concurrent_transmission(1);
  config.rdma_control().set_max_rdma_write_bandwidth_ratio(1.0);
  client::StorageMessenger messenger(config);
  ASSERT_OK(messenger.start());
  net::RDMAControlImpl other(config.rdma_control());
  ASSERT_OK(other.start());

  const auto destination = addresses();
  auto read = [&] {
    auto result = folly::coro::blockingWait(messenger.batchRead(destination, read_));
    ASSERT_OK(result);
    ASSERT_EQ(result->results.size(), 1);
    ASSERT_RESULT_EQ(buffer_.size(), result->results.front().lengthInfo);
    expectBuffer(kDataByte);
  };
  auto &storage = serverConfigs_.front().storage();
  storage.set_rdma_transmission_req_timeout(3_s);
  ASSERT_NO_FATAL_FAILURE(read());  // Establish the connection before timing admission.
  auto device = net::IBDevice::all().front();
  ASSERT_FALSE(device->ports().empty());
  auto takeSlot = [&] {
    return folly::coro::blockingWait(other.acquireRead(device->id(), device->ports().begin()->first, 1, 1_s));
  };
  auto held = takeSlot();
  ASSERT_OK(held);
  ASSERT_TRUE(*held);
  std::memset(buffer_.ptr(), 0, buffer_.size());
  auto pending = messenger.batchRead(destination, read_).scheduleOn(&requestExe_).start();
  // Observe the outstanding reverse RPC, so time spent preparing the disk read cannot
  // accidentally satisfy the check for a blocked receiver.
  bool awaitingAdmission = false;
  auto until = RelativeTime::now() + 2_s;
  while (!pending.isReady() && RelativeTime::now() < until) {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    awaitingAdmission = std::any_of(samples.begin(), samples.end(), [](const auto &sample) {
      return sample.name == "storage.apply_transmission.current" && sample.isNumber() && sample.number() > 0;
    });
    if (awaitingAdmission) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(awaitingAdmission);
  // A local semaphore would grant the reverse RPC immediately despite the other client.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(pending.isReady());
  *held = {};
  auto result = std::move(pending).get();
  ASSERT_OK(result);
  expectBuffer(kDataByte);

  held = takeSlot();
  ASSERT_OK(held);
  ASSERT_TRUE(*held);
  // Old storage skips a zero-timeout callback and proceeds after a timed-out callback.
  for (auto timeout : {0_ms, 40_ms}) {
    storage.set_rdma_transmission_req_timeout(timeout);
    std::memset(buffer_.ptr(), 0, buffer_.size());
    ASSERT_NO_FATAL_FAILURE(read());
  }
  *held = {};
  ++read_.retryCount;
  storage.set_rdma_transmission_req_timeout(1_s);
  std::memset(buffer_.ptr(), 0, buffer_.size());
  ASSERT_NO_FATAL_FAILURE(read());
}

}  // namespace
}  // namespace hf3fs::storage
