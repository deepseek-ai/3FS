#include <array>
#include <folly/executors/ManualExecutor.h>
#include <folly/synchronization/Baton.h>
#include <thread>

#include "client/storage/StorageClientHelper.h"
#include "client/storage/StorageClientImpl.h"
#include "common/utils/SemaphoreGuard.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage::client {
namespace {

class AdmissionTestClient : public StorageClientImpl {
 public:
  using StorageClientImpl::sendOpsWithRetry;

  AdmissionTestClient(const Config &config, test::FakeMgmtdClient &mgmtd)
      : StorageClientImpl(ClientId::random(), config, *mgmtd.asCommon()) {}

  using StorageClientImpl::batchMultiUpdateWithoutRetry;

  Semaphore &admission(bool perServer) {
    return perServer ? writeConcurrencyLimit_.getPerServerSemaphore(NodeId(1))
                     : writeConcurrencyLimit_.getConcurrencySemaphore();
  }

  bool reserveChannels(std::span<UpdateChannel> channels) {
    auto batch = chanAllocator_.batch();
    for (auto &channel : channels) batch.allocate(channel);
    return batch.commit();
  }

  void releaseChannels(std::span<UpdateChannel> channels, MultiUpdateIO &update) {
    auto batch = chanAllocator_.batch();
    for (auto &channel : channels) {
      if (channel.id != ChannelId(0)) batch.release(channel);
    }
    update.releaseChannel(batch);
  }

  void allocateChannel(UpdateOp &op) {
    auto batch = chanAllocator_.batch();
    op.allocateChannel(batch, false);
    ASSERT_TRUE(batch.commit());
  }
};

std::shared_ptr<hf3fs::client::RoutingInfo> routing(uint64_t version) {
  auto raw = std::make_shared<flat::RoutingInfo>();
  raw->routingInfoVersion = flat::RoutingInfoVersion(version);
  auto &chain = raw->chains[flat::ChainId(1)];
  chain.chainId = flat::ChainId(1);
  chain.chainVersion = flat::ChainVersion(version);
  auto &chainTarget = chain.targets.emplace_back();
  chainTarget.targetId = flat::TargetId(1);
  chainTarget.publicState = flat::PublicTargetState::SERVING;
  auto &target = raw->targets[flat::TargetId(1)];
  target.targetId = flat::TargetId(1);
  target.publicState = flat::PublicTargetState::SERVING;
  target.chainId = flat::ChainId(1);
  target.nodeId = flat::NodeId(1);
  return std::make_shared<hf3fs::client::RoutingInfo>(raw, SteadyClock::now());
}

TEST(TestMultiUpdateAdmission, QueuedBatchesDoNotReserveChannelsAndRecheckRouting) {
  for (bool perServer : {true, false}) {
    for (bool exhaustChannels : {false, true}) {
      for (bool reallocate : {false, true}) {
        SCOPED_TRACE(
            fmt::format("perServer={} exhaustChannels={} reallocate={}", perServer, exhaustChannels, reallocate));
        StorageClient::Config config;
        config.traffic_control().write().set_max_concurrent_requests(1);
        config.traffic_control().write().set_max_concurrent_requests_per_server(1);
        config.traffic_control().set_reallocate_channel(reallocate);
        test::FakeMgmtdClient mgmtd(std::make_shared<flat::RoutingInfo>());
        AdmissionTestClient client(config, mgmtd);
        client.setCurrentRoutingInfo(routing(1));

        // No RPC is sent: routing changes before admission completes. An empty buffer is
        // sufficient to select the RDMA path without requiring RDMA hardware or a server.
        IOBuffer buffer(net::RDMABuf{});
        std::array<UpdateOp, 2> ops{client.createWriteUpdate(ChainId(1), ChunkId(1, 1), 0, 0, 4096, nullptr, &buffer),
                                    client.createWriteUpdate(ChainId(1), ChunkId(1, 2), 0, 0, 4096, nullptr, &buffer)};
        auto update = client.createMultiUpdateIO(ops);
        std::vector<MultiUpdateIO *> updates{&update};
        flat::UserInfo userInfo;
        ClientRequestContext ctx(StorageClient::MethodType::batchMultiUpdate, userInfo, nullptr, config);
        WriteOptions options;
        options.debug().set_bypass_disk_io(true);
        std::vector<UpdateChannel> reserved(exhaustChannels ? UpdateChannelAllocator::kMaxNumChannels : 0);
        ASSERT_TRUE(client.reserveChannels(reserved));

        SemaphoreGuard blocker(client.admission(perServer));
        blocker.wait();
        folly::ManualExecutor executor;
        auto future =
            client.batchMultiUpdateWithoutRetry(ctx, updates, userInfo, options).scheduleOn(&executor).start();
        executor.drain();
        EXPECT_FALSE(future.isReady());
        EXPECT_FALSE(update.allocatedChannel());

        client.setCurrentRoutingInfo(routing(2));
        blocker.release();
        executor.drain();
        EXPECT_TRUE(future.isReady());
        EXPECT_EQ(update.statusCode(), StorageClientCode::kRoutingVersionMismatch);
        EXPECT_FALSE(update.allocatedChannel());
        client.releaseChannels(reserved, update);
        ASSERT_OK(std::move(future).get());
      }
    }
  }
}

TEST(TestMultiUpdateAdmission, InlineBatchesBypassWriteAdmission) {
  for (bool buffered : {false, true}) {
    SCOPED_TRACE(buffered);
    StorageClient::Config config;
    config.traffic_control().write().set_max_concurrent_requests(1);
    config.traffic_control().write().set_max_concurrent_requests_per_server(1);
    if (buffered) config.set_max_inline_write_bytes(1);
    test::FakeMgmtdClient mgmtd(std::make_shared<flat::RoutingInfo>());
    AdmissionTestClient client(config, mgmtd);
    client.setCurrentRoutingInfo(routing(1));
    IOBuffer buffer(net::RDMABuf{});
    auto op = client.createWriteUpdate(ChainId(1), ChunkId(1, 1), 0, 0, 4096, nullptr, buffered ? &buffer : nullptr);
    auto update = client.createMultiUpdateIO({&op, 1});
    std::vector<MultiUpdateIO *> updates{&update};
    flat::UserInfo userInfo;
    ClientRequestContext ctx(StorageClient::MethodType::batchMultiUpdate, userInfo, nullptr, config);
    WriteOptions options;
    options.debug().set_bypass_disk_io(true);

    // Exhaustion completes the inline attempt locally, so no network or server is needed.
    std::vector<UpdateChannel> reserved(UpdateChannelAllocator::kMaxNumChannels);
    ASSERT_TRUE(client.reserveChannels(reserved));
    SemaphoreGuard perServer(client.admission(true));
    SemaphoreGuard global(client.admission(false));
    perServer.wait();
    global.wait();
    folly::ManualExecutor executor;
    auto future = client.batchMultiUpdateWithoutRetry(ctx, updates, userInfo, options).scheduleOn(&executor).start();
    executor.drain();
    EXPECT_TRUE(future.isReady());
    perServer.release();
    global.release();
    executor.drain();
    EXPECT_EQ(update.statusCode(), StorageClientCode::kResourceBusy);
    EXPECT_TRUE(op.inlineXmit);
    client.releaseChannels(reserved, update);
    ASSERT_OK(std::move(future).get());
  }
}

TEST(TestMultiUpdateAdmission, CancellationReleasesAssignedChannels) {
  StorageClient::Config config;
  test::FakeMgmtdClient mgmtd(std::make_shared<flat::RoutingInfo>());
  AdmissionTestClient client(config, mgmtd);

  IOBuffer buffer(net::RDMABuf{});
  auto op = client.createWriteUpdate(ChainId(1), ChunkId(1, 1), 0, 0, 4096, nullptr, &buffer);
  client.allocateChannel(op);
  ASSERT_TRUE(op.allocatedChannel());

  ClientRequestContext requestCtx(StorageClient::MethodType::batchMultiUpdate, {}, nullptr, config);
  std::vector<UpdateOp *> ops{&op};
  folly::CancellationSource cancellation;
  folly::Baton<> sendStarted;
  std::function<CoTryTask<void>(const std::vector<UpdateOp *> &)> sendOps =
      [&sendStarted](const std::vector<UpdateOp *> &) -> CoTryTask<void> {
    sendStarted.post();
    co_await folly::coro::sleep(1_h);
    co_return Void{};
  };

  std::thread worker([&] {
    folly::coro::blockingWait(
        folly::coro::co_withCancellation(cancellation.getToken(),
                                         client.sendOpsWithRetry(requestCtx, ops, sendOps, config.retry())));
  });
  sendStarted.wait();
  std::this_thread::sleep_for(100_ms);
  cancellation.requestCancellation();
  worker.join();

  EXPECT_EQ(op.statusCode(), StorageClientCode::kRequestCanceled);
  EXPECT_FALSE(op.allocatedChannel());
}

}  // namespace
}  // namespace hf3fs::storage::client
