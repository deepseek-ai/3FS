#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>

#include "common/net/Client.h"
#include "common/net/NodeSharedConcurrency.h"
#include "common/net/RDMAPull.h"
#include "common/net/Server.h"
#include "common/serde/ClientContext.h"
#include "common/serde/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::net::test {
namespace {

struct PullTestReq {
  SERDE_STRUCT_FIELD(pull, RDMAPullRequest{});
  SERDE_STRUCT_FIELD(bytes, uint32_t{});
  SERDE_STRUCT_FIELD(ownedSource, false);
  SERDE_STRUCT_FIELD(destinations, std::vector<RDMAPullDestinationSpan>{});
  SERDE_STRUCT_FIELD(responseDelayMs, uint32_t{});
};

struct PullTestRsp {
  SERDE_STRUCT_FIELD(pull, RDMAPullResult{});
};

struct LegacyRDMAPullRequest {
  SERDE_STRUCT_FIELD(transferId, Uuid{});
  SERDE_STRUCT_FIELD(maxSegmentBytes, uint32_t{});
  SERDE_STRUCT_FIELD(maxTotalBytes, uint64_t{});
};

SERDE_SERVICE(PullTestService, 87) {
  // Connection-pipe service mirroring RDMAPull: always reachable, bypass the whitelist.
  static constexpr bool kAccessControl = false;
  SERDE_SERVICE_METHOD(get, 1, PullTestReq, PullTestRsp);
};

class PullTestServiceImpl : public serde::ServiceWrapper<PullTestServiceImpl, PullTestService> {
 public:
  PullTestServiceImpl()
      : sender_(config_) {}

  CoTryTask<PullTestRsp> get(serde::CallContext &ctx, const PullTestReq &req) {
    std::string bytes;
    bytes.resize(req.bytes);
    for (size_t i = 0; i < bytes.size(); ++i) {
      bytes[i] = char(i % 251);
    }
    if (req.ownedSource) {
      std::vector<RDMABuf> buffers;
      for (size_t offset = 0; offset < bytes.size();) {
        auto length = std::min<size_t>(31, bytes.size() - offset);
        auto buffer = RDMABuf::allocate(length);
        if (!buffer) {
          co_return makeError(RPCCode::kRDMANoBuf);
        }
        std::memcpy(buffer.ptr(), bytes.data() + offset, length);
        buffers.emplace_back(std::move(buffer));
        offset += length;
      }
      auto result = req.pull.explicitDestinationLayout
                        ? co_await sender_.sendBorrowedExplicit(ctx, req.pull, buffers, req.destinations)
                        : co_await sender_.sendBorrowed(ctx, req.pull, buffers);
      CO_RETURN_ON_ERROR(result);
      if (req.responseDelayMs != 0) {
        co_await folly::coro::sleep(std::chrono::milliseconds(req.responseDelayMs));
      }
      co_return PullTestRsp{std::move(*result)};
    }
    auto result = co_await sender_.send(ctx, req.pull, bytes);
    CO_RETURN_ON_ERROR(result);
    if (req.responseDelayMs != 0) {
      co_await folly::coro::sleep(std::chrono::milliseconds(req.responseDelayMs));
    }
    co_return PullTestRsp{std::move(*result)};
  }

 private:
  RDMAPullConfig config_;
  RDMAPullSender sender_;
};

class TestRDMAPull : public SetupIB {
 public:
  void SetUp() override {
    serverConfig_.groups(0).set_network_type(Address::RDMA);
    server_ = std::make_unique<Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    ASSERT_OK(server_->addSerdeService(std::make_unique<PullTestServiceImpl>()));
    ASSERT_OK(server_->start());

    client_ = std::make_unique<Client>(clientConfig_);
    ASSERT_OK(client_->start());
    receiver_ = &client_->rdmaPullReceiver();
  }

  void TearDown() override {
    client_->stopAndJoin();
    client_.reset();
    server_->stopAndJoin();
  }

  Address serverAddr() const { return server_->groups().front()->addressList().front(); }

 protected:
  Client::Config clientConfig_;
  std::unique_ptr<Client> client_;
  RDMAPullReceiver *receiver_{};
  Server::Config serverConfig_;
  std::unique_ptr<Server> server_;
};

class TestRDMAPullNoAdmission : public TestRDMAPull {
 public:
  void SetUp() override {
    clientConfig_.rdma_control().set_max_concurrent_transmission(0);
    TestRDMAPull::SetUp();
  }
};

class TestRDMAPullNodeShared : public TestRDMAPull {
 protected:
  void SetUp() override {
    clientConfig_.rdma_control().set_node_shared_directory(Path(directory_.path().string()));
    clientConfig_.rdma_control().set_enable_node_shared(true);
    clientConfig_.rdma_control().set_max_concurrent_transmission(1);
    TestRDMAPull::SetUp();
  }

  folly::test::TemporaryDirectory directory_;
};

TEST_F(TestRDMAPullNodeShared, SharedAdmissionBeforeRDMAPost) {
  auto peer = NodeSharedConcurrency::open(Path(directory_.path().string()));
  ASSERT_OK(peer);
  auto occupied = (*peer)->tryAcquire(1);
  ASSERT_OK(occupied);
  ASSERT_TRUE(*occupied);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Bound the reverse handler's admission independently of the original request.
    clientConfig_.rdma_pull().set_post_timeout(100_ms);
    auto ctx = client_->serdeCtx(serverAddr());
    auto blocked = receiver_->prepare(257);
    CO_ASSERT_OK(blocked);
    auto refused = co_await PullTestService<>::get(ctx, PullTestReq{blocked->request(), 257});
    CO_ASSERT_ERROR(refused, RPCCode::kRequestExpired);

    CO_ASSERT_OK((*peer)->release());
    auto next = receiver_->prepare(257);
    CO_ASSERT_OK(next);
    auto response = co_await PullTestService<>::get(ctx, PullTestReq{next->request(), 257});
    CO_ASSERT_OK(response);
    auto data = next->finish(response->pull);
    CO_ASSERT_OK(data);
    CO_ASSERT_EQ(data->size, 257);
    CO_ASSERT_EQ(uint8_t(data->bytes[256]), 5);
    auto returned = (*peer)->tryAcquire(1);
    CO_ASSERT_OK(returned);
    CO_ASSERT_TRUE(*returned);
    CO_ASSERT_OK((*peer)->release());
  }());
}

TEST(TestRDMAPullSerde, ExplicitLayoutUsesTrailingFields) {
  LegacyRDMAPullRequest oldRequest{Uuid::random(), 4096, 1_MB};
  RDMAPullRequest newRequest;
  ASSERT_OK(serde::deserialize(newRequest, serde::serialize(oldRequest)));
  ASSERT_FALSE(newRequest.explicitDestinationLayout);

  newRequest.explicitDestinationLayout = true;
  LegacyRDMAPullRequest decodedOldRequest;
  ASSERT_OK(serde::deserialize(decodedOldRequest, serde::serialize(newRequest)));
  ASSERT_EQ(decodedOldRequest.transferId, newRequest.transferId);
}

TEST_F(TestRDMAPull, StagingSegments) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto ticketResult = receiver_->prepare(1024);
    CO_ASSERT_OK(ticketResult);
    auto ticket = std::move(*ticketResult);
    clientConfig_.rdma_pull().set_segment_size(1_B);  // Existing tickets retain their advertised limit.

    PullTestReq req{ticket.request(), 257};
    req.pull.maxSegmentBytes = 64;
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req);
    CO_ASSERT_OK(rsp);

    auto data = ticket.finish(rsp->pull);
    CO_ASSERT_OK(data);
    CO_ASSERT_EQ(data->size, 257);
    CO_ASSERT_EQ(data->bytes.size(), 257);
    CO_ASSERT_EQ(rsp->pull.segmentCount, 5);
    for (size_t i = 0; i < data->bytes.size(); ++i) {
      CO_ASSERT_EQ(uint8_t(data->bytes[i]), i % 251);
    }
  }));
}

TEST_F(TestRDMAPull, OwnedDestination) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto destination = RDMABuf::allocate(257);
    CO_ASSERT_TRUE(destination.valid());
    std::vector<OwnedRDMABuffer> buffers;
    buffers.emplace_back(std::move(destination));
    auto ticketResult = receiver_->prepareOwned(std::move(buffers));
    CO_ASSERT_OK(ticketResult);
    auto ticket = std::move(*ticketResult);

    PullTestReq req{ticket.request(), 257, true};
    req.pull.maxSegmentBytes = 64;
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req);
    CO_ASSERT_OK(rsp);

    auto data = ticket.finish(rsp->pull);
    CO_ASSERT_OK(data);
    CO_ASSERT_TRUE(data->bytes.empty());
    CO_ASSERT_EQ(data->buffers.size(), 1);
    for (size_t i = 0; i < data->size; ++i) {
      CO_ASSERT_EQ(data->buffers.front().buffer().ptr()[i], i % 251);
    }
  }));
}

TEST_F(TestRDMAPull, ExplicitDestinationLayout) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto first = RDMABuf::allocate(80);
    auto second = RDMABuf::allocate(100);
    auto third = RDMABuf::allocate(157);
    CO_ASSERT_TRUE(first.valid());
    CO_ASSERT_TRUE(second.valid());
    CO_ASSERT_TRUE(third.valid());

    std::vector<OwnedRDMADestination> buffers;
    buffers.push_back({7, OwnedRDMABuffer(std::move(first))});
    buffers.push_back({3, OwnedRDMABuffer(std::move(second))});
    buffers.push_back({9, OwnedRDMABuffer(std::move(third))});
    auto ticketResult = receiver_->prepareOwnedExplicit(std::move(buffers));
    CO_ASSERT_OK(ticketResult);
    auto ticket = std::move(*ticketResult);

    PullTestReq req{ticket.request(), 257, true};
    req.pull.maxSegmentBytes = 64;
    req.destinations = {{7, 10, 20}, {3, 0, 100}, {9, 20, 137}};
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req);
    CO_ASSERT_OK(rsp);
    rsp->pull.checksum = 0x12345678;  // Explicit layout relies on the application's checksum.

    auto data = ticket.finish(rsp->pull);
    CO_ASSERT_OK(data);
    CO_ASSERT_EQ(data->size, 257);
    CO_ASSERT_EQ(rsp->pull.segmentCount, 1);
    CO_ASSERT_EQ(data->destinations, req.destinations);
    CO_ASSERT_EQ(data->buffers.size(), 3);
    for (size_t i = 0; i < 20; ++i) {
      CO_ASSERT_EQ(data->buffers[0].buffer().ptr()[10 + i], i % 251);
    }
    for (size_t i = 0; i < 100; ++i) {
      CO_ASSERT_EQ(data->buffers[1].buffer().ptr()[i], (20 + i) % 251);
    }
    for (size_t i = 0; i < 137; ++i) {
      CO_ASSERT_EQ(data->buffers[2].buffer().ptr()[20 + i], (120 + i) % 251);
    }
  }));
}

TEST_F(TestRDMAPull, ExplicitDestinationLayoutSupportsManySources) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    constexpr uint32_t sourceCount = 1025;
    constexpr uint32_t sourceSize = 31;
    constexpr uint32_t totalSize = sourceCount * sourceSize;
    auto destination = RDMABuf::allocate(totalSize);
    CO_ASSERT_TRUE(destination.valid());

    std::vector<OwnedRDMADestination> buffers;
    buffers.push_back({0, OwnedRDMABuffer(std::move(destination))});
    auto ticketResult = receiver_->prepareOwnedExplicit(std::move(buffers));
    CO_ASSERT_OK(ticketResult);
    auto ticket = std::move(*ticketResult);

    PullTestReq req{ticket.request(), totalSize, true};
    req.destinations = {{0, 0, totalSize}};
    // The server registers one tiny source buffer per 31-byte extent and the client issues one
    // RDMA read per source, so the pull costs ~0.3-0.8s on CI runners (MR registration scales with
    // the number of IB devices and runners differ by 2-3x). That does not fit the 1000ms default
    // RPC timeout, so give this case the same explicit budget as the other long transfers here.
    UserRequestOptions options;
    options.timeout = 30_s;
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req, &options);
    CO_ASSERT_OK(rsp);

    auto data = ticket.finish(rsp->pull);
    CO_ASSERT_OK(data);
    CO_ASSERT_EQ(data->size, totalSize);
    CO_ASSERT_EQ(data->destinations, req.destinations);
    for (size_t i = 0; i < data->size; ++i) {
      CO_ASSERT_EQ(data->buffers.front().buffer().ptr()[i], i % 251);
    }
  }));
}

TEST_F(TestRDMAPull, ExplicitDestinationLayoutRejectsSizeMismatch) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto destination = RDMABuf::allocate(257);
    CO_ASSERT_TRUE(destination.valid());
    std::vector<OwnedRDMADestination> buffers;
    buffers.push_back({0, OwnedRDMABuffer(std::move(destination))});
    auto ticketResult = receiver_->prepareOwnedExplicit(std::move(buffers));
    CO_ASSERT_OK(ticketResult);

    PullTestReq req{ticketResult->request(), 257, true};
    req.destinations = {{0, 0, 256}};
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req);
    CO_ASSERT_FALSE(rsp);
    auto returned = co_await ticketResult->cancelAndTakeOwned(10_ms);
    CO_ASSERT_EQ(returned.size(), 1);
  }));
}

TEST_F(TestRDMAPull, ApplicationTimeoutReturnsOwnedDestinationAfterCompletedPull) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto destination = RDMABuf::allocate(257);
    CO_ASSERT_TRUE(destination.valid());
    auto *ptr = destination.ptr();

    std::vector<OwnedRDMADestination> buffers;
    buffers.push_back({0, OwnedRDMABuffer(std::move(destination))});
    auto ticketResult = receiver_->prepareOwnedExplicit(std::move(buffers));
    CO_ASSERT_OK(ticketResult);

    PullTestReq req{ticketResult->request(), 257, true};
    req.destinations = {{0, 0, 257}};
    req.responseDelayMs = 500;

    UserRequestOptions options;
    options.timeout = 100_ms;
    options.closeTransportOnTimeout = false;
    serde::Timestamp timestamp;
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req, &options, &timestamp);
    CO_ASSERT_ERROR(rsp, RPCCode::kTimeout);

    auto returned = co_await ticketResult->cancelAndTakeOwned(10_ms);
    CO_ASSERT_EQ(returned.size(), 1);
    CO_ASSERT_EQ(returned.front().buffer().ptr(), ptr);
    for (size_t i = 0; i < returned.front().buffer().size(); ++i) {
      CO_ASSERT_EQ(returned.front().buffer().ptr()[i], i % 251);
    }
  }));
}

TEST_F(TestRDMAPullNoAdmission, ApplicationTimeoutBeforePostPreventsLateDestinationWrite) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto destination = RDMABuf::allocate(257);
    CO_ASSERT_TRUE(destination.valid());
    std::memset(destination.ptr(), 0xA5, destination.size());
    auto *ptr = destination.ptr();

    std::vector<OwnedRDMADestination> buffers;
    buffers.push_back({0, OwnedRDMABuffer(std::move(destination))});
    auto ticketResult = receiver_->prepareOwnedExplicit(std::move(buffers));
    CO_ASSERT_OK(ticketResult);

    PullTestReq req{ticketResult->request(), 257, true};
    req.destinations = {{0, 0, 257}};

    UserRequestOptions options;
    options.timeout = 100_ms;
    options.closeTransportOnTimeout = false;
    serde::Timestamp timestamp;
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req, &options, &timestamp);
    CO_ASSERT_FALSE(rsp);

    auto returned = co_await ticketResult->cancelAndTakeOwned(10_ms);
    CO_ASSERT_EQ(returned.size(), 1);
    CO_ASSERT_EQ(returned.front().buffer().ptr(), ptr);

    // The reverse handler may still be unwinding its timed-out admission wait. Once
    // cancellation returned an unposted destination, no late handler is allowed to
    // post a read or modify memory that the caller has already reclaimed.
    std::memset(returned.front().buffer().ptr(), 0x5A, returned.front().buffer().size());
    co_await folly::coro::sleep(200_ms);
    for (size_t i = 0; i < returned.front().buffer().size(); ++i) {
      CO_ASSERT_EQ(returned.front().buffer().ptr()[i], 0x5A);
    }
  }));
}

TEST_F(TestRDMAPull, LargePayloadOverOneGiB) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    constexpr uint32_t total = 1_GB + 1_MB;
    auto ticketResult = receiver_->prepare(total);
    CO_ASSERT_OK(ticketResult);
    auto ticket = std::move(*ticketResult);

    PullTestReq req{ticket.request(), total};
    UserRequestOptions options;
    options.timeout = 600_s;
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req, &options);
    CO_ASSERT_OK(rsp);
    CO_ASSERT_EQ(rsp->pull.totalBytes, total);
    CO_ASSERT_GT(rsp->pull.segmentCount, 1);

    auto data = ticket.finish(rsp->pull);
    CO_ASSERT_OK(data);
    CO_ASSERT_EQ(data->size, total);
    CO_ASSERT_EQ(data->bytes.size(), total);
    for (uint64_t offset : {0ul,
                            1ul,
                            251ul,
                            4096ul,
                            4194303ul,
                            4194304ul,
                            4194305ul,
                            uint64_t(total) / 2,
                            uint64_t(total) - 2,
                            uint64_t(total) - 1}) {
      CO_ASSERT_EQ(uint8_t(data->bytes[offset]), offset % 251);
    }
  }));
}

TEST_F(TestRDMAPull, EmptyPayload) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto ticketResult = receiver_->prepare(1024);
    CO_ASSERT_OK(ticketResult);
    auto ticket = std::move(*ticketResult);

    PullTestReq req{ticket.request(), 0};
    auto ctx = client_->serdeCtx(serverAddr());
    auto rsp = co_await PullTestService<>::get(ctx, req);
    CO_ASSERT_OK(rsp);

    auto data = ticket.finish(rsp->pull);
    CO_ASSERT_OK(data);
    CO_ASSERT_TRUE(data->bytes.empty());
    CO_ASSERT_EQ(data->size, 0);
    CO_ASSERT_EQ(rsp->pull.segmentCount, 0);
  }));
}

TEST_F(TestRDMAPull, RejectsMismatchedSummary) {
  auto ticketResult = receiver_->prepare(1024);
  ASSERT_OK(ticketResult);
  auto ticket = std::move(*ticketResult);
  auto result = ticket.finish(RDMAPullResult{ticket.request().transferId, 1, 0, 0});
  ASSERT_FALSE(result);
  ASSERT_EQ(result.error().code(), StatusCode::kDataCorruption);
}

TEST_F(TestRDMAPull, ReturnsCancelledOwnedDestination) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    auto destination = RDMABuf::allocate(257);
    CO_ASSERT_TRUE(destination.valid());
    auto *ptr = destination.ptr();
    std::vector<OwnedRDMABuffer> buffers;
    buffers.emplace_back(std::move(destination));
    auto ticketResult = receiver_->prepareOwned(std::move(buffers));
    CO_ASSERT_OK(ticketResult);
    auto buffersResult = co_await ticketResult->cancelAndTakeOwned();
    CO_ASSERT_EQ(buffersResult.size(), 1);
    CO_ASSERT_EQ(buffersResult.front().buffer().ptr(), ptr);
  }));
}

TEST_F(TestRDMAPull, ReturnsOwnedDestinationAfterReceiverDestruction) {
  folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> {
    RDMAPullConfig config;
    RDMAControlImpl::Config controlConfig;
    auto receiver = std::make_shared<RDMAPullReceiver>(config, std::make_shared<RDMAControlImpl>(controlConfig));
    auto destination = RDMABuf::allocate(257);
    CO_ASSERT_TRUE(destination.valid());
    auto *ptr = destination.ptr();
    std::vector<OwnedRDMABuffer> buffers;
    buffers.emplace_back(std::move(destination));
    auto ticketResult = receiver->prepareOwned(std::move(buffers));
    CO_ASSERT_OK(ticketResult);
    receiver.reset();
    auto buffersResult = co_await ticketResult->cancelAndTakeOwned();
    CO_ASSERT_EQ(buffersResult.size(), 1);
    CO_ASSERT_EQ(buffersResult.front().buffer().ptr(), ptr);
  }));
}

}  // namespace
}  // namespace hf3fs::net::test
