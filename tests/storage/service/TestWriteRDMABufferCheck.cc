#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Timeout.h>
#include <string_view>

#include "common/net/RequestStatus.h"
#include "common/net/Server.h"
#include "fbs/storage/Service.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

class TestRequestStatus : public serde::ServiceWrapper<TestRequestStatus, net::RequestStatus> {
 public:
  enum class Reply { Actual, Expired, Error };

  CoTryTask<net::RequestStatusRsp> query(serde::CallContext &ctx, const net::RequestStatusReq &req) {
    ++calls;
    entered.post();
    if (waitForRelease) {
      co_await release;
    }
    auto result = co_await actual_.query(ctx, req);
    if (result) {
      observedPending = result->pending;
    }
    finished.post();
    switch (reply) {
      case Reply::Expired:
        co_return net::RequestStatusRsp{false};
      case Reply::Error:
        co_return makeError(RPCCode::kRequestRefused);
      case Reply::Actual:
        co_return result;
    }
    co_return makeError(StatusCode::kInvalidArg);
  }

  Reply reply = Reply::Actual;
  bool waitForRelease = false;
  std::atomic<size_t> calls{0};
  std::atomic<bool> observedPending{false};
  folly::coro::Baton entered;
  folly::coro::Baton release;
  folly::coro::Baton finished;

 private:
  net::RequestStatusImpl actual_;
};

class WriteRDMABufferCheckFabric : public UnitTestFabric, public ::testing::Test {
 protected:
  WriteRDMABufferCheckFabric()
      : UnitTestFabric(SystemSetupConfig{4_KB, 1, 1, 1, {folly::fs::temp_directory_path()}}) {}

  virtual bool isUpdate() const { return false; }

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    // Verification is unrelated to these RPC checks. Drain it while the storage
    // listener is still running so teardown cannot leave a self-RPC retrying.
    serverConfigs_.front().verify_worker().set_enable_verify(false);
    ASSERT_OK(StorageServerHelper::components(*storageServers_.front()).verifyWorker.stopAndJoin());
    endpointConfig_.set_groups_length(1);
    endpoint_ = std::make_unique<net::Server>(endpointConfig_);
    ASSERT_OK(endpoint_->setup());
    status_ = std::make_shared<TestRequestStatus>();
    ASSERT_OK(endpoint_->addSerdeService(status_));
    ASSERT_OK(endpoint_->start());

    auto target = TargetMapHelper::targetMap(*storageServers_.front()).getByChainId({firstChainId_, kInitChainVer()});
    ASSERT_OK(target);
    target_ = (*target)->storageTarget;
  }

  void TearDown() override {
    if (status_) {
      status_->release.post();
    }
    if (endpoint_) {
      endpoint_->stopAndJoin();
    }
    target_.reset();
    tearDownStorageSystem();
  }

  net::Address serverAddr() const { return storageServers_.front()->groups().front()->addressList().front(); }

  UpdateIO payload(ChunkId chunkId, const net::RDMABuf &buffer, bool inlineData = false) {
    UpdateIO io;
    io.key = {{firstChainId_, kInitChainVer()}, chunkId};
    io.length = buffer.size();
    io.chunkSize = setupConfig_.chunk_size();
    io.updateType = UpdateType::WRITE;
    io.updateVer = ChunkVer{1};
    io.checksum = ChecksumInfo{ChecksumType::NONE, 0};
    if (inlineData) {
      io.inlinebuf.data.assign(buffer.ptr(), buffer.ptr() + buffer.size());
    } else {
      io.rdmabuf = buffer.toRemoteBuf();
    }
    return io;
  }

  UpdateIO removePayload(ChunkId chunkId, ChunkVer updateVer = ChunkVer{2}) {
    UpdateIO io;
    io.key = {{firstChainId_, kInitChainVer()}, chunkId};
    io.updateType = UpdateType::REMOVE;
    io.updateVer = updateVer;
    return io;
  }

  CoTryTask<IOResult> send(UpdateIO io, bool check = true, const net::UserRequestOptions *options = nullptr) {
    auto ctx = endpoint_->serdeCtxCreator()(net::AddressList(serverAddr()));
    auto tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
    auto flags = check ? static_cast<uint32_t>(FeatureFlags::CHECK_RDMA_BUFFER) : uint32_t{};
    if (isUpdate()) {
      UpdateReq req;
      req.payload = std::move(io);
      req.options.skipDeduplication = true;
      req.tag = tag;
      req.featureFlags = flags;
      auto rsp = co_await StorageSerde<>::update(ctx, req, options);
      CO_RETURN_ON_ERROR(rsp);
      co_return std::move(rsp->result);
    }
    WriteReq req;
    req.payload = std::move(io);
    req.tag = tag;
    req.featureFlags = flags;
    auto rsp = co_await StorageSerde<>::write(ctx, req, options);
    CO_RETURN_ON_ERROR(rsp);
    co_return std::move(rsp->result);
  }

  void expectContents(ChunkId chunkId, uint8_t expected) {
    std::vector<uint8_t> bytes(4_KB);
    auto result = readFromChunk(firstChainId_, chunkId, bytes);
    ASSERT_OK(result.lengthInfo);
    ASSERT_EQ(*result.lengthInfo, bytes.size());
    ASSERT_EQ(bytes, std::vector<uint8_t>(bytes.size(), expected));
  }

  void expectRejected(const Result<IOResult> &result, int code, size_t numOps = 2) {
    if (isUpdate()) {
      ASSERT_ERROR(result, code);
    } else {
      ASSERT_OK(result);
      auto *item = &*result;
      for (size_t i = 0; i < numOps; ++i) {
        ASSERT_NE(item, nullptr);
        ASSERT_ERROR(item->lengthInfo, code);
        item = item->next.get();
      }
      ASSERT_EQ(item, nullptr);
    }
  }

  void rejectWriteBatch(TestRequestStatus::Reply reply, int code, bool inlineOnly = false) {
    const ChunkId existing(1, 1);
    const ChunkId created(1, 2);
    std::vector<uint8_t> original(4_KB, 0x31);
    ASSERT_OK(writeToChunk(firstChainId_, existing, original).lengthInfo);
    auto buffer = net::RDMABuf::allocate(4_KB);
    ASSERT_TRUE(buffer.valid());
    std::memset(buffer.ptr(), 0x72, buffer.size());
    auto io = payload(existing, buffer, true);
    io.updateVer = ChunkVer{2};
    io.next = std::make_unique<UpdateIO>(payload(created, buffer, inlineOnly));
    status_->reply = reply;

    auto result = folly::coro::blockingWait(send(std::move(io)));
    expectRejected(result, code);
    ASSERT_EQ(status_->calls, 1);
    ASSERT_TRUE(status_->observedPending);
    expectContents(existing, 0x31);
    ASSERT_ERROR(target_->queryChunk(created), StorageCode::kChunkMetadataNotFound);
  }

  void rejectRemove(TestRequestStatus::Reply reply, int code) {
    const ChunkId existing(1, 1);
    std::vector<uint8_t> original(4_KB, 0x31);
    ASSERT_OK(writeToChunk(firstChainId_, existing, original).lengthInfo);
    auto before = target_->queryChunk(existing);
    ASSERT_OK(before);
    status_->reply = reply;

    auto result = folly::coro::blockingWait(send(removePayload(existing)));
    expectRejected(result, code, 1);
    ASSERT_EQ(status_->calls, 1);
    ASSERT_TRUE(status_->observedPending);
    auto after = target_->queryChunk(existing);
    ASSERT_OK(after);
    ASSERT_EQ(*after, *before);
    expectContents(existing, 0x31);
  }

  void timeoutRejectsUpdate(bool inlineData) {
    auto buffer = net::RDMABuf::allocate(4_KB);
    ASSERT_TRUE(buffer.valid());
    std::memset(buffer.ptr(), 0x42, buffer.size());
    const ChunkId chunkId(1, 1);
    status_->waitForRelease = true;
    auto transport = folly::coro::blockingWait(
        endpoint_->groups().front()->ioWorker().acquireTransport(net::AddressList(serverAddr()), 5_s));
    ASSERT_OK(transport);

    net::UserRequestOptions options;
    options.timeout = 500_ms;
    options.closeTransportOnTimeout = false;
    // Omit a timestamp so the delayed reverse handler can observe removal from the
    // actual Waiter before the server's separate query deadline expires.
    options.logLongRunningThreshold = 0_ms;
    options.reportMetrics = false;
    auto future = send(payload(chunkId, buffer, inlineData), true, &options).scheduleOn(&requestExe_).start();
    auto release = folly::makeGuard([&] {
      status_->release.post();
      if (future.valid()) {
        future.wait();
      }
    });
    folly::coro::blockingWait(
        folly::coro::timeout([&]() -> CoTask<void> { co_await status_->entered; }(), std::chrono::seconds(5)));
    auto result = std::move(future).get();
    ASSERT_ERROR(result, RPCCode::kTimeout);
    ASSERT_FALSE((*transport)->invalidated());
    std::memset(buffer.ptr(), 0xE7, buffer.size());
    status_->release.post();
    folly::coro::blockingWait(
        folly::coro::timeout([&]() -> CoTask<void> { co_await status_->finished; }(), std::chrono::seconds(5)));
    ASSERT_FALSE(status_->observedPending);

    // The query completes before handleUpdate releases the locks. Acquiring the
    // same chunk lock waits for that request to finish, including any late commit.
    const std::set<ChunkId> chunks{chunkId};
    auto locks = folly::coro::blockingWait(
        folly::coro::timeout(target_->lockChunks(chunks, "buffer-check-test"), std::chrono::seconds(5)));
    ASSERT_ERROR(target_->queryChunk(chunkId), StorageCode::kChunkMetadataNotFound);
    ASSERT_FALSE((*transport)->invalidated());
    ASSERT_EQ(status_->calls, 1);
  }

  net::Server::Config endpointConfig_;
  std::unique_ptr<net::Server> endpoint_;
  std::shared_ptr<TestRequestStatus> status_;
  std::shared_ptr<StorageTarget> target_;
};

class TestWriteRDMABufferCheck : public WriteRDMABufferCheckFabric, public ::testing::WithParamInterface<bool> {
 protected:
  bool isUpdate() const override { return GetParam(); }
};

TEST_P(TestWriteRDMABufferCheck, PendingRequestCommitsWholeRDMABatch) {
  auto buffer = net::RDMABuf::allocate(8_KB);
  ASSERT_TRUE(buffer.valid());
  std::memset(buffer.ptr(), 0x15, 4_KB);
  std::memset(buffer.ptr() + 4_KB, 0xA3, 4_KB);
  auto io = payload(ChunkId(1, 1), buffer.first(4_KB));
  io.next = std::make_unique<UpdateIO>(payload(ChunkId(1, 2), buffer.last(4_KB)));

  auto result = folly::coro::blockingWait(send(std::move(io)));
  ASSERT_OK(result);
  ASSERT_OK(result->lengthInfo);
  ASSERT_NE(result->next, nullptr);
  ASSERT_OK(result->next->lengthInfo);
  ASSERT_EQ(status_->calls, 1);
  ASSERT_TRUE(status_->observedPending);
  expectContents(ChunkId(1, 1), 0x15);
  expectContents(ChunkId(1, 2), 0xA3);
}

TEST_P(TestWriteRDMABufferCheck, ExpiredRequestRejectsInlineAndRDMAOperationsBeforeUpdating) {
  rejectWriteBatch(TestRequestStatus::Reply::Expired, RPCCode::kRequestExpired);
}

TEST_P(TestWriteRDMABufferCheck, QueryErrorRejectsInlineAndRDMAOperationsBeforeUpdating) {
  rejectWriteBatch(TestRequestStatus::Reply::Error, RPCCode::kRequestRefused);
}

TEST_P(TestWriteRDMABufferCheck, ExpiredRequestRejectsWholeInlineBatchBeforeUpdating) {
  rejectWriteBatch(TestRequestStatus::Reply::Expired, RPCCode::kRequestExpired, true);
}

TEST_P(TestWriteRDMABufferCheck, QueryErrorRejectsWholeInlineBatchBeforeUpdating) {
  rejectWriteBatch(TestRequestStatus::Reply::Error, RPCCode::kRequestRefused, true);
}

TEST_P(TestWriteRDMABufferCheck, ExpiredRequestDoesNotRemoveChunk) {
  rejectRemove(TestRequestStatus::Reply::Expired, RPCCode::kRequestExpired);
}

TEST_P(TestWriteRDMABufferCheck, QueryErrorDoesNotRemoveChunk) {
  rejectRemove(TestRequestStatus::Reply::Error, RPCCode::kRequestRefused);
}

TEST_P(TestWriteRDMABufferCheck, LegacyRDMARequestDoesNotQuery) {
  auto buffer = net::RDMABuf::allocate(4_KB);
  ASSERT_TRUE(buffer.valid());
  std::memset(buffer.ptr(), 0x42, buffer.size());
  status_->reply = TestRequestStatus::Reply::Error;

  auto result = folly::coro::blockingWait(send(payload(ChunkId(1, 1), buffer), false));
  ASSERT_OK(result);
  ASSERT_OK(result->lengthInfo);
  ASSERT_EQ(status_->calls, 0);
  expectContents(ChunkId(1, 1), 0x42);
}

TEST_P(TestWriteRDMABufferCheck, PendingRequestCommitsWholeInlineBatch) {
  auto buffer = net::RDMABuf::allocate(8_KB);
  ASSERT_TRUE(buffer.valid());
  std::memset(buffer.ptr(), 0x15, 4_KB);
  std::memset(buffer.ptr() + 4_KB, 0xA3, 4_KB);
  auto io = payload(ChunkId(1, 1), buffer.first(4_KB), true);
  io.next = std::make_unique<UpdateIO>(payload(ChunkId(1, 2), buffer.last(4_KB), true));

  auto result = folly::coro::blockingWait(send(std::move(io)));
  ASSERT_OK(result);
  ASSERT_OK(result->lengthInfo);
  ASSERT_NE(result->next, nullptr);
  ASSERT_OK(result->next->lengthInfo);
  ASSERT_EQ(status_->calls, 1);
  ASSERT_TRUE(status_->observedPending);
  expectContents(ChunkId(1, 1), 0x15);
  expectContents(ChunkId(1, 2), 0xA3);
}

TEST_P(TestWriteRDMABufferCheck, LegacyInlineRequestDoesNotQuery) {
  auto buffer = net::RDMABuf::allocate(4_KB);
  ASSERT_TRUE(buffer.valid());
  std::memset(buffer.ptr(), 0x42, buffer.size());
  status_->reply = TestRequestStatus::Reply::Error;

  auto result = folly::coro::blockingWait(send(payload(ChunkId(1, 1), buffer, true), false));
  ASSERT_OK(result);
  ASSERT_OK(result->lengthInfo);
  ASSERT_EQ(status_->calls, 0);
  expectContents(ChunkId(1, 1), 0x42);
}

TEST_P(TestWriteRDMABufferCheck, PendingRequestRemovesChunk) {
  const ChunkId existing(1, 1);
  std::vector<uint8_t> original(4_KB, 0x31);
  ASSERT_OK(writeToChunk(firstChainId_, existing, original).lengthInfo);

  auto result = folly::coro::blockingWait(send(removePayload(existing)));
  ASSERT_OK(result);
  ASSERT_OK(result->lengthInfo);
  ASSERT_EQ(status_->calls, 1);
  ASSERT_TRUE(status_->observedPending);
  ASSERT_ERROR(target_->queryChunk(existing), StorageCode::kChunkMetadataNotFound);
}

TEST_P(TestWriteRDMABufferCheck, LegacyRemoveRequestDoesNotQuery) {
  const ChunkId existing(1, 1);
  std::vector<uint8_t> original(4_KB, 0x31);
  ASSERT_OK(writeToChunk(firstChainId_, existing, original).lengthInfo);
  status_->reply = TestRequestStatus::Reply::Error;

  auto result = folly::coro::blockingWait(send(removePayload(existing), false));
  ASSERT_OK(result);
  ASSERT_OK(result->lengthInfo);
  ASSERT_EQ(status_->calls, 0);
  ASSERT_ERROR(target_->queryChunk(existing), StorageCode::kChunkMetadataNotFound);
}

TEST_P(TestWriteRDMABufferCheck, TimeoutKeepsConnectionAndRejectsReusedBuffer) { timeoutRejectsUpdate(false); }

TEST_P(TestWriteRDMABufferCheck, TimeoutRejectsInlineRequestAfterCallerStopsWaiting) { timeoutRejectsUpdate(true); }

TEST_P(TestWriteRDMABufferCheck, ExpiredECStartAfterPublishPreservesMetaAndDoesNotRecreateGc) {
  const ChunkId metaId(0x11, 1);
  const ChunkId gcId(0x12, 1);
  auto buffer = net::RDMABuf::allocate(29);
  ASSERT_TRUE(buffer.valid());
  std::memset(buffer.ptr(), 0x31, buffer.size());

  // EC start: assert Meta is absent and create the writer's Gc record.
  auto start = removePayload(metaId, ChunkVer{1});
  start.flags = UpdateFlags::FailIfExists | UpdateFlags::FromBlobClient;
  start.next = std::make_unique<UpdateIO>(payload(gcId, buffer, true));
  start.next->flags = UpdateFlags::FailIfExists | UpdateFlags::InlineChunk | UpdateFlags::FromBlobClient;
  start.next->desiredTag = "in-progress-gc";
  auto started = folly::coro::blockingWait(send(start, false));
  ASSERT_OK(started);
  ASSERT_OK(started->lengthInfo);
  ASSERT_NE(started->next, nullptr);
  ASSERT_OK(started->next->lengthInfo);

  // EC publish atomically creates Meta and removes the Gc record. Replaying
  // start now would otherwise see a committed REMOVE plus a fresh Gc WRITE.
  std::memset(buffer.ptr(), 0x72, buffer.size());
  auto publish = payload(metaId, buffer, true);
  publish.flags = UpdateFlags::FailIfExists | UpdateFlags::InlineChunk | UpdateFlags::FromBlobClient;
  publish.desiredTag = "published-meta";
  publish.next = std::make_unique<UpdateIO>(removePayload(gcId));
  publish.next->expectedTag = "in-progress-gc";
  auto published = folly::coro::blockingWait(send(std::move(publish), false));
  ASSERT_OK(published);
  ASSERT_OK(published->lengthInfo);
  ASSERT_NE(published->next, nullptr);
  ASSERT_OK(published->next->lengthInfo);
  auto before = target_->queryChunk(metaId);
  ASSERT_OK(before);
  ASSERT_EQ(before->etag, "published-meta");
  ASSERT_ERROR(target_->queryChunk(gcId), StorageCode::kChunkMetadataNotFound);

  status_->reply = TestRequestStatus::Reply::Expired;
  auto replay = folly::coro::blockingWait(send(std::move(start)));
  expectRejected(replay, RPCCode::kRequestExpired);
  ASSERT_EQ(status_->calls, 1);
  auto after = target_->queryChunk(metaId);
  ASSERT_OK(after);
  ASSERT_EQ(*after, *before);
  ASSERT_ERROR(target_->queryChunk(gcId), StorageCode::kChunkMetadataNotFound);
}

INSTANTIATE_TEST_SUITE_P(WriteAndUpdate, TestWriteRDMABufferCheck, ::testing::Bool(), [](const auto &info) {
  return info.param ? "Update" : "Write";
});

// Match the storage wire IDs while exposing only the method used by forwarding.
SERDE_SERVICE(ForwardBufferCheckStorage, 3) {
  static constexpr auto kAdminMethodIds = std::array<uint16_t, 1>{3};
  SERDE_SERVICE_METHOD(update, 3, UpdateReq, UpdateRsp);
};

class ForwardBufferCheckSuccessor
    : public serde::ServiceWrapper<ForwardBufferCheckSuccessor, ForwardBufferCheckStorage> {
 public:
  CoTryTask<UpdateRsp> update(serde::CallContext &ctx, const UpdateReq &req) {
    flags = req.featureFlags;
    fromClient = req.options.fromClient;
    if (req.payload.isWrite()) {
      if (!req.payload.inlinebuf.data.empty()) {
        const auto &data = req.payload.inlinebuf.data;
        if (data.size() != req.payload.length ||
            !std::all_of(data.begin(), data.end(), [](uint8_t byte) { return byte == 0xB4; })) {
          co_return makeError(StatusCode::kDataCorruption);
        }
      } else {
        auto buffer = net::RDMABuf::allocate(req.payload.length);
        if (!buffer) {
          co_return makeError(RPCCode::kRDMANoBuf);
        }
        auto transmission = ctx.readTransmission();
        CO_RETURN_ON_ERROR(transmission.add(req.payload.rdmabuf, buffer));
        CO_RETURN_ON_ERROR(co_await transmission.post(1_s));
        if (!std::all_of(buffer.ptr(), buffer.ptr() + buffer.size(), [](uint8_t byte) { return byte == 0xB4; })) {
          co_return makeError(StatusCode::kDataCorruption);
        }
      }
    }
    if (BITFLAGS_CONTAIN(req.featureFlags, FeatureFlags::CHECK_RDMA_BUFFER)) {
      serde::ClientContext reverse(ctx.transport());
      net::UserRequestOptions options;
      options.timeout = 1_s;
      options.closeTransportOnTimeout = false;
      auto status = co_await net::RequestStatus<>::query(reverse, net::RequestStatusReq{ctx.packet().uuid}, &options);
      CO_RETURN_ON_ERROR(status);
      if (!status->pending) {
        co_return makeError(RPCCode::kRequestExpired);
      }
      ++checks;
    }
    UpdateRsp rsp;
    rsp.tag = req.tag;
    rsp.result.lengthInfo = req.payload.length;
    rsp.result.commitVer = req.payload.updateVer;
    rsp.result.commitChainVer = req.payload.key.vChainId.chainVer;
    rsp.result.checksum = req.payload.checksum;
    co_return rsp;
  }

  std::atomic<uint32_t> flags{0};
  std::atomic<bool> fromClient{true};
  std::atomic<size_t> checks{0};
};

class TestForwardRDMABufferCheck : public WriteRDMABufferCheckFabric {};

TEST_F(TestForwardRDMABufferCheck, HotUpdateAddsFlagAndPreservesInheritedFlag) {
  auto successor = std::make_shared<ForwardBufferCheckSuccessor>();
  ASSERT_OK(endpoint_->addSerdeService(successor));
  auto &components = StorageServerHelper::components(*storageServers_.front());
  auto &config = serverConfigs_.front().reliable_forwarding();
  ASSERT_FALSE(config.enable_write_rdma_buffer_check());

  auto targetResult = components.targetMap.getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(targetResult);
  auto target = **targetResult;
  target.successor.emplace();
  target.successor->targetInfo.publicState = flat::PublicTargetState::SERVING;
  target.successor->nodeInfo.app.serviceGroups = endpoint_->getServiceGroupInfos();
  auto buffer = net::RDMABuf::allocate(4_KB);
  ASSERT_TRUE(buffer.valid());
  std::memset(buffer.ptr(), 0xB4, buffer.size());

  UpdateReq req;
  req.options.fromClient = true;
  CommitContext commit;
  size_t expectedChecks = 0;
  // Reuse the same forwarder and messenger across changes in both directions.
  for (bool enabled : {false, true, false}) {
    config.set_enable_write_rdma_buffer_check(enabled);
    for (bool inherited : {false, true}) {
      for (auto mode : {"rdma", "inline", "remove"}) {
        SCOPED_TRACE(fmt::format("enabled={}, inherited={}, mode={}", enabled, inherited, mode));
        const bool rdma = std::string_view(mode) == "rdma";
        const bool remove = std::string_view(mode) == "remove";
        req.payload = remove ? removePayload(ChunkId(1, 1), ChunkVer{1}) : payload(ChunkId(1, 1), buffer, !rdma);
        req.payload.rdmabuf = {};
        commit.remoteBuf = rdma ? buffer.toRemoteBuf() : net::RDMARemoteBuf{};
        req.featureFlags = static_cast<uint32_t>(rdma ? FeatureFlags::RDMAXMIT_ONLY : FeatureFlags::INLINEXMIT_ONLY);
        if (inherited) {
          req.featureFlags |= static_cast<uint32_t>(FeatureFlags::CHECK_RDMA_BUFFER);
        }
        auto originalFlags = req.featureFlags;
        auto result =
            folly::coro::blockingWait(components.reliableForwarding.doForward(req, 0, target, commit, (5_s).asMs()));
        ASSERT_OK(result.lengthInfo);
        ASSERT_EQ(*result.lengthInfo, req.payload.length);
        auto expectedFlags = originalFlags;
        if (enabled) {
          expectedFlags |= static_cast<uint32_t>(FeatureFlags::CHECK_RDMA_BUFFER);
        }
        ASSERT_EQ(successor->flags, expectedFlags);
        ASSERT_FALSE(successor->fromClient);
        ASSERT_EQ(req.featureFlags, originalFlags);
        expectedChecks += enabled || inherited;
        ASSERT_EQ(successor->checks, expectedChecks);
      }
    }
  }
  // The reverse queries reached the storage messenger that owns the forwarded
  // request, rather than this fixture's original-client service.
  ASSERT_EQ(status_->calls, 0);
}

}  // namespace
}  // namespace hf3fs::storage
