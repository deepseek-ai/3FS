#include <atomic>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <mutex>

#include "client/storage/RpcRdmaSafety.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageMessenger.h"
#include "common/net/Server.h"
#include "common/net/Transport.h"
#include "common/serde/CallContext.h"
#include "common/serde/Serde.h"
#include "common/serde/Service.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"

namespace hf3fs::storage::client::rdma_safety_test {
struct Plain {
  SERDE_STRUCT_FIELD(value, uint64_t{});
};
struct WithRdma {
  SERDE_STRUCT_FIELD(value, uint64_t{});
  SERDE_STRUCT_FIELD(buffer, net::RDMARemoteBuf{});
};
struct NestedRdma {
  SERDE_STRUCT_FIELD(payloads, std::vector<std::optional<WithRdma>>{});
};
struct Recursive {
  SERDE_STRUCT_FIELD(next, CopyablePtr<Recursive>{});
};
struct Opaque {
  net::RDMARemoteBuf buffer;
};
struct CopyableOpaque {
  using is_serde_copyable = void;
  uint64_t address;
};
struct CustomWire {
  SERDE_STRUCT_FIELD(value, uint64_t{});
  net::RDMARemoteBuf hiddenBuffer;
};
}  // namespace hf3fs::storage::client::rdma_safety_test

template <>
struct hf3fs::serde::SerdeMethod<hf3fs::storage::client::rdma_safety_test::CustomWire> {
  static void serialize(const hf3fs::storage::client::rdma_safety_test::CustomWire &, auto &) {}
};

namespace hf3fs::storage::client {
namespace {

using detail::definitelyNoRdmaRemoteBuffer;

TEST(StorageSpaceInfoSerde, DiskMetadataIsCompatibleWithLegacyResponses) {
  struct LegacySpaceInfo {
    SERDE_STRUCT_FIELD(path, std::string{});
    SERDE_STRUCT_FIELD(capacity, uint64_t{});
    SERDE_STRUCT_FIELD(free, uint64_t{});
    SERDE_STRUCT_FIELD(available, uint64_t{});
    SERDE_STRUCT_FIELD(targetIds, std::vector<flat::TargetId>{});
    SERDE_STRUCT_FIELD(manufacturer, std::string{});
    SERDE_STRUCT_FIELD(firmware, std::string{});
  };
  struct LegacySpaceInfoRsp {
    SERDE_STRUCT_FIELD(spaceInfos, std::vector<LegacySpaceInfo>{});
  };

  const LegacySpaceInfoRsp legacy{.spaceInfos = {{.path = "/disk1", .capacity = 100, .free = 50, .available = 40},
                                                 {.path = "/disk2", .capacity = 200, .free = 80, .available = 70}}};
  const auto originalWire = serde::serialize(legacy);
  SpaceInfoRsp newClient;
  ASSERT_OK(serde::deserialize(newClient, originalWire));
  ASSERT_EQ(newClient.spaceInfos.size(), 2);
  EXPECT_EQ(newClient.spaceInfos[0].mediaType, DiskMediaType::UNKNOWN);
  EXPECT_EQ(newClient.spaceInfos[1].mediaType, DiskMediaType::UNKNOWN);
  EXPECT_FALSE(newClient.spaceInfos[0].qosRuleIndex);
  EXPECT_FALSE(newClient.spaceInfos[1].qosRuleIndex);
  newClient.spaceInfos[0].mediaType = DiskMediaType::SSD;
  newClient.spaceInfos[1].mediaType = DiskMediaType::HDD;
  newClient.spaceInfos[0].qosRuleIndex = 0;
  const auto updatedWire = serde::serialize(newClient);

  LegacySpaceInfoRsp oldClient;
  ASSERT_OK(serde::deserialize(oldClient, updatedWire));
  EXPECT_EQ(serde::serialize(oldClient), originalWire);

  SpaceInfoRsp updatedClient;
  ASSERT_OK(serde::deserialize(updatedClient, updatedWire));
  ASSERT_EQ(updatedClient.spaceInfos.size(), 2);
  EXPECT_EQ(updatedClient.spaceInfos[0].mediaType, DiskMediaType::SSD);
  EXPECT_EQ(updatedClient.spaceInfos[1].mediaType, DiskMediaType::HDD);
  EXPECT_EQ(updatedClient.spaceInfos[0].qosRuleIndex, 0u);
  EXPECT_FALSE(updatedClient.spaceInfos[1].qosRuleIndex);
}

TEST(StorageRpcRdmaSafety, RecursivelyChecksFieldsAndContainers) {
  using namespace rdma_safety_test;
  static_assert(definitelyNoRdmaRemoteBuffer<Plain>());
  static_assert(definitelyNoRdmaRemoteBuffer<std::vector<std::optional<Plain>>>());
  static_assert(definitelyNoRdmaRemoteBuffer<std::array<Plain, 2>>());
  static_assert(definitelyNoRdmaRemoteBuffer<Plain[2]>());
  static_assert(definitelyNoRdmaRemoteBuffer<std::map<uint32_t, Plain>>());
  static_assert(definitelyNoRdmaRemoteBuffer<std::variant<Plain, std::string>>());
  static_assert(definitelyNoRdmaRemoteBuffer<CopyablePtr<Plain>>());
  static_assert(definitelyNoRdmaRemoteBuffer<std::shared_ptr<Plain>>());
  static_assert(!definitelyNoRdmaRemoteBuffer<WithRdma>());
  static_assert(!definitelyNoRdmaRemoteBuffer<NestedRdma>());
  static_assert(!definitelyNoRdmaRemoteBuffer<std::array<WithRdma, 0>>());
  static_assert(!definitelyNoRdmaRemoteBuffer<WithRdma[2]>());
  static_assert(!definitelyNoRdmaRemoteBuffer<std::map<uint32_t, WithRdma>>());
  static_assert(!definitelyNoRdmaRemoteBuffer<std::variant<Plain, WithRdma>>());
  static_assert(!definitelyNoRdmaRemoteBuffer<CopyablePtr<WithRdma>>());
  static_assert(!definitelyNoRdmaRemoteBuffer<std::shared_ptr<WithRdma>>());
}

TEST(StorageRpcRdmaSafety, UnknownAndCustomTypesFailClosed) {
  using namespace rdma_safety_test;
  static_assert(!definitelyNoRdmaRemoteBuffer<net::RDMARemoteBuf>());
  // A local RDMABuf is opaque, so it also fails closed without special handling.
  static_assert(!definitelyNoRdmaRemoteBuffer<net::RDMABuf>());
  static_assert(!definitelyNoRdmaRemoteBuffer<Opaque>());
  static_assert(!definitelyNoRdmaRemoteBuffer<CopyableOpaque>());
  static_assert(!definitelyNoRdmaRemoteBuffer<CustomWire>());
  static_assert(!definitelyNoRdmaRemoteBuffer<Recursive>());
  static_assert(!definitelyNoRdmaRemoteBuffer<Plain *>());
}

TEST(StorageRpcRdmaSafety, StorageRequestsNeedExplicitPolicies) {
  static_assert(definitelyNoRdmaRemoteBuffer<QueryLastChunkReq>());
  static_assert(definitelyNoRdmaRemoteBuffer<RemoveChunksReq>());
  static_assert(definitelyNoRdmaRemoteBuffer<SyncStartReq>());
  static_assert(definitelyNoRdmaRemoteBuffer<MergeQueryChunksReq>());
  static_assert(!definitelyNoRdmaRemoteBuffer<BatchReadReq>());
  static_assert(!definitelyNoRdmaRemoteBuffer<WriteReq>());
  static_assert(!definitelyNoRdmaRemoteBuffer<UpdateReq>());
}

#define MESSAGE_METHODS(X)                                                   \
  X(queryLastChunk, 5, QueryLastChunkReq, QueryLastChunkRsp)                 \
  X(truncateChunks, 6, TruncateChunksReq, TruncateChunksRsp)                 \
  X(removeChunks, 7, RemoveChunksReq, RemoveChunksRsp)                       \
  X(syncStart, 8, SyncStartReq, TargetSyncInfo)                              \
  X(syncDone, 9, SyncDoneReq, SyncDoneRsp)                                   \
  X(spaceInfo, 10, SpaceInfoReq, SpaceInfoRsp)                               \
  X(createTarget, 11, CreateTargetReq, CreateTargetRsp)                      \
  X(queryChunk, 12, QueryChunkReq, QueryChunkRsp)                            \
  X(getAllChunkMetadata, 13, GetAllChunkMetadataReq, GetAllChunkMetadataRsp) \
  X(listChunks, 14, ListChunksReq, ListChunksRsp)                            \
  X(batchCopy, 15, BatchCopyReq, BatchCopyRsp)                               \
  X(offlineTarget, 16, OfflineTargetReq, OfflineTargetRsp)                   \
  X(removeTarget, 17, RemoveTargetReq, RemoveTargetRsp)                      \
  X(queryTargets, 18, QueryTargetsReq, QueryTargetsRsp)                      \
  X(enableTarget, 20, EnableTargetReq, EnableTargetRsp)                      \
  X(syncScan, 22, SyncScanReq, SyncChunkPage)                                \
  X(mergeQueryChunks, 23, MergeQueryChunksReq, MergeQueryChunksRsp)

// Match storage wire IDs without requiring the chunk engine.
SERDE_SERVICE(DelayedStorageSerde, 3) {
  static constexpr bool kAccessControl = false;
#define DECLARE_METHOD(name, id, req, rsp) SERDE_SERVICE_METHOD(name, id, req, rsp);
  MESSAGE_METHODS(DECLARE_METHOD)
#undef DECLARE_METHOD
  SERDE_SERVICE_METHOD(batchRead, 1, BatchReadReq, BatchReadRsp);
  SERDE_SERVICE_METHOD(write, 2, WriteReq, WriteRsp);
  SERDE_SERVICE_METHOD(update, 3, UpdateReq, UpdateRsp);
};

class DelayedStorageService : public serde::ServiceWrapper<DelayedStorageService, DelayedStorageSerde> {
 public:
  net::TransportPtr lastTransport() {
    std::lock_guard lock(mutex_);
    return lastTransport_;
  }

  std::atomic<int64_t> lastTimeoutUs{};

  void recordTransport(serde::CallContext &ctx) {
    std::lock_guard lock(mutex_);
    lastTransport_ = ctx.transport();
    lastTimeoutUs = ctx.packet().timestamp ? ctx.packet().timestamp->timeout : 0;
  }

#define HANDLE_METHOD(name, id, req, rsp)                        \
  CoTryTask<rsp> name(serde::CallContext &ctx, const req &) {    \
    recordTransport(ctx);                                        \
    co_await folly::coro::sleep(std::chrono::milliseconds(250)); \
    co_return rsp{};                                             \
  }
  MESSAGE_METHODS(HANDLE_METHOD)
#undef HANDLE_METHOD

  CoTryTask<BatchReadRsp> batchRead(serde::CallContext &ctx, const BatchReadReq &req) {
    recordTransport(ctx);
    if (req.retryCount != 0) co_await folly::coro::sleep(std::chrono::milliseconds(250));
    co_return BatchReadRsp{};
  }

  CoTryTask<WriteRsp> write(serde::CallContext &ctx, const WriteReq &req) {
    recordTransport(ctx);
    if (req.retryCount != 0) co_await folly::coro::sleep(std::chrono::milliseconds(250));
    co_return WriteRsp{};
  }

  CoTryTask<UpdateRsp> update(serde::CallContext &ctx, const UpdateReq &req) {
    recordTransport(ctx);
    if (req.retryCount != 0) co_await folly::coro::sleep(std::chrono::milliseconds(250));
    co_return UpdateRsp{};
  }

 private:
  std::mutex mutex_;
  net::TransportPtr lastTransport_;
};

class TestStorageMessenger : public net::test::SetupIB {
 protected:
  void SetUp() override {
    serverConfig_.groups(0).set_network_type(net::Address::RDMA);
    server_ = std::make_unique<net::Server>(serverConfig_);
    ASSERT_OK(server_->setup());
    auto service = std::make_unique<DelayedStorageService>();
    service_ = service.get();
    ASSERT_OK(server_->addSerdeService(std::move(service)));
    ASSERT_OK(server_->start());

    messenger_ = std::make_unique<StorageMessenger>(storageConfig_.net_client(), [this] {
      return storageConfig_.keep_transport_on_non_rdma_timeout();
    });
    ASSERT_OK(messenger_->start());
  }

  void TearDown() override {
    messenger_->stopAndJoin();
    server_->stopAndJoin();
  }

  template <auto Method, typename Req>
  void checkTimeout(Req req, bool closes, net::RDMAAffinity affinity = {}) {
    net::AddressList addresses{server_->groups().front()->addressList().front()};
    addresses.affinity = affinity;
    net::UserRequestOptions options;
    options.timeout = 5_s;
    // An unsafe request must close even if a caller accidentally disables it;
    // a safe request must keep the connection even with the legacy default.
    options.closeTransportOnTimeout = !closes;
    ASSERT_OK(folly::coro::blockingWait((messenger_.get()->*Method)(addresses, req, &options, nullptr)));
    const auto originalTransport = service_->lastTransport();
    if constexpr (requires { req.retryCount; }) req.retryCount = 1;
    options.timeout = 100_ms;
    const auto closesBefore = net::Transport::closeIBInvocationCount();
    const auto result = folly::coro::blockingWait((messenger_.get()->*Method)(addresses, req, &options, nullptr));
    ASSERT_ERROR(result, RPCCode::kTimeout);
    EXPECT_EQ(net::Transport::closeIBInvocationCount() - closesBefore, closes ? 1 : 0);
    EXPECT_EQ(options.closeTransportOnTimeout, !closes);
    EXPECT_EQ(options.timeout, 100_ms);
    // Allow the timed-out response to arrive, then verify subsequent RPCs work.
    folly::coro::blockingWait(folly::coro::sleep(std::chrono::milliseconds(300)));
    if constexpr (requires { req.retryCount; }) req.retryCount = 0;
    options.timeout = 5_s;
    ASSERT_OK(folly::coro::blockingWait((messenger_.get()->*Method)(addresses, req, &options, nullptr)));
    if (closes) {
      EXPECT_NE(service_->lastTransport(), originalTransport);
    } else {
      EXPECT_EQ(service_->lastTransport(), originalTransport);
    }
  }

  template <typename Req, auto Method>
  void checkWrites() {
    Req req;
    req.payload.updateType = UpdateType::WRITE;
    checkTimeout<Method>(req, false);  // zero-length write
    req.payload.updateType = static_cast<UpdateType>(255);
    checkTimeout<Method>(req, true);  // unknown operations are conservative
    req.payload.updateType = UpdateType::WRITE;
    req.payload.length = 1;
    checkTimeout<Method>(req, true);  // missing remote descriptor is not an inline write
    req.payload.rdmabuf = net::RDMARemoteBuf(1, 1, {});
    req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
    checkTimeout<Method>(req, true);  // misleading hint must not bypass the fence
    req.payload.inlinebuf.data = {1};
    checkTimeout<Method>(req, false);  // inline takes precedence over rdmabuf
    req.payload.next = std::make_unique<UpdateIO>();
    req.payload.next->updateType = UpdateType::WRITE;
    req.payload.next->length = 1;
    req.payload.next->rdmabuf = net::RDMARemoteBuf(1, 1, {});
    checkTimeout<Method>(req, true);  // inline head, RDMA tail
    BITFLAGS_SET(req.featureFlags, FeatureFlags::CHECK_RDMA_BUFFER);
    checkTimeout<Method>(req, false);  // existing protected write protocol
    // A sender-status check alone cannot reclaim an in-flight GPU source.
    checkTimeout<Method>(req, true, {net::RDMAAffinity::kAll, net::RDMAAffinity::kAll});
    req.featureFlags = 0;
    req.payload.next->inlinebuf.data = {2};
    checkTimeout<Method>(req, false);  // all inline chain
    for (const auto type : {UpdateType::REMOVE, UpdateType::TRUNCATE, UpdateType::EXTEND, UpdateType::COMMIT}) {
      req.payload.updateType = type;
      req.payload.inlinebuf = {};
      req.payload.next->updateType = type;
      req.payload.next->inlinebuf = {};
      checkTimeout<Method>(req, false);
    }
  }

  DelayedStorageService *service_ = nullptr;
  net::Server::Config serverConfig_;
  std::unique_ptr<net::Server> server_;
  StorageClient::Config storageConfig_;
  std::unique_ptr<StorageMessenger> messenger_;
};

TEST_F(TestStorageMessenger, ControlRequestsCarryBudgetWithoutMetrics) {
  const net::AddressList addresses{server_->groups().front()->addressList().front()};
  net::UserRequestOptions options;
  options.reportMetrics = false;
  options.logLongRunningThreshold = 0_ms;
  options.timeout = 5_s;
  auto check = [&](auto method, const auto &req) {
    service_->lastTimeoutUs = 0;
    ASSERT_OK(folly::coro::blockingWait((messenger_.get()->*method)(addresses, req, &options, nullptr)));
    EXPECT_EQ(service_->lastTimeoutUs.load(), options.timeout->asUs().count());
  };
  check(&StorageMessenger::syncStart, SyncStartReq{});
  check(&StorageMessenger::syncScan, SyncScanReq{});
  check(&StorageMessenger::syncDone, SyncDoneReq{});
  check(&StorageMessenger::offlineTarget, OfflineTargetReq{});
  check(&StorageMessenger::getAllChunkMetadata, GetAllChunkMetadataReq{});

  // Both resync paths call syncDone without per-request options.
  ASSERT_OK(storageConfig_.net_client().update(toml::table{{"default_timeout", "3s"}}, /*isHotUpdate=*/true));
  ASSERT_OK(folly::coro::blockingWait(messenger_->syncDone(addresses, SyncDoneReq{})));
  EXPECT_EQ(service_->lastTimeoutUs.load(), (3_s).asUs().count());
}

TEST_F(TestStorageMessenger, MessageTimeoutKeepsConnection) {
  checkTimeout<&StorageMessenger::queryLastChunk>(QueryLastChunkReq{}, false);
  checkTimeout<&StorageMessenger::truncateChunks>(TruncateChunksReq{}, false);
  checkTimeout<&StorageMessenger::removeChunks>(RemoveChunksReq{}, false);
  checkTimeout<&StorageMessenger::syncStart>(SyncStartReq{}, false);
  checkTimeout<&StorageMessenger::syncDone>(SyncDoneReq{}, false);
  checkTimeout<&StorageMessenger::querySpaceInfo>(SpaceInfoReq{}, false);
  checkTimeout<&StorageMessenger::createTarget>(CreateTargetReq{}, false);
  checkTimeout<&StorageMessenger::queryChunk>(QueryChunkReq{}, false);
  checkTimeout<&StorageMessenger::getAllChunkMetadata>(GetAllChunkMetadataReq{}, false);
  checkTimeout<&StorageMessenger::listChunks>(ListChunksReq{}, false);
  checkTimeout<&StorageMessenger::batchCopy>(BatchCopyReq{}, false);
  checkTimeout<&StorageMessenger::offlineTarget>(OfflineTargetReq{}, false);
  checkTimeout<&StorageMessenger::removeTarget>(RemoveTargetReq{}, false);
  checkTimeout<&StorageMessenger::queryTargets>(QueryTargetsReq{}, false);
  checkTimeout<&StorageMessenger::enableTarget>(EnableTargetReq{}, false);
  checkTimeout<&StorageMessenger::syncScan>(SyncScanReq{}, false);
  checkTimeout<&StorageMessenger::mergeQueryChunks>(MergeQueryChunksReq{}, false);
}
#undef MESSAGE_METHODS

TEST_F(TestStorageMessenger, WriteTimeoutProtectsRemoteBuffers) { checkWrites<WriteReq, &StorageMessenger::write>(); }

TEST_F(TestStorageMessenger, UpdateTimeoutProtectsRemoteBuffers) {
  checkWrites<UpdateReq, &StorageMessenger::update>();
}

TEST_F(TestStorageMessenger, HotRollbackPreservesRdmaSafety) {
  BatchReadReq read;
  read.payloads.resize(1);
  read.payloads[0].length = 1;
  WriteReq write;
  write.payload.updateType = UpdateType::WRITE;
  write.payload.length = 1;
  write.payload.inlinebuf.data = {1};
  UpdateReq update;
  update.payload = write.payload;
  // Change the live config without rebuilding the messenger, including re-enable.
  for (const bool enabled : {true, false, true}) {
    SCOPED_TRACE(enabled);
    ASSERT_OK(storageConfig_.update(toml::table{{"keep_transport_on_non_rdma_timeout", enabled}},
                                    /*isHotUpdate=*/true));
    checkTimeout<&StorageMessenger::querySpaceInfo>(SpaceInfoReq{}, !enabled);
    checkTimeout<&StorageMessenger::batchRead>(read, !enabled);
    checkTimeout<&StorageMessenger::write>(write, !enabled);
    checkTimeout<&StorageMessenger::update>(update, !enabled);

    auto rdmaRead = read;
    rdmaRead.payloads[0].rdmabuf = net::RDMARemoteBuf(1, 1, {});
    checkTimeout<&StorageMessenger::batchRead>(rdmaRead, true);
    auto rdmaWrite = write;
    rdmaWrite.payload.inlinebuf = {};
    rdmaWrite.payload.rdmabuf = net::RDMARemoteBuf(1, 1, {});
    checkTimeout<&StorageMessenger::write>(rdmaWrite, true);
    BITFLAGS_SET(rdmaWrite.featureFlags, FeatureFlags::CHECK_RDMA_BUFFER);
    checkTimeout<&StorageMessenger::write>(rdmaWrite, false);
    auto checkedUpdate = update;
    checkedUpdate.payload = rdmaWrite.payload;
    checkedUpdate.featureFlags = rdmaWrite.featureFlags;
    checkTimeout<&StorageMessenger::update>(checkedUpdate, false);

    auto pullRead = read;
    pullRead.rdmaPull = {Uuid::random(), 1, 1, true};
    pullRead.payloads[0].flags = ReadFlags::RDMAPULL;
    checkTimeout<&StorageMessenger::batchRead>(pullRead, false);
    pullRead.payloads[0].rdmabuf = net::RDMARemoteBuf(1, 1, {});
    checkTimeout<&StorageMessenger::batchRead>(pullRead, true);
    SyncStartReq sync;
    sync.rdmaPull = pullRead.rdmaPull;
    checkTimeout<&StorageMessenger::syncStart>(sync, false);
    checkTimeout<&StorageMessenger::syncStart>(SyncStartReq{}, !enabled);
  }
}

TEST_F(TestStorageMessenger, ReadTimeoutProtectsEveryRemoteBuffer) {
  BatchReadReq req;
  checkTimeout<&StorageMessenger::batchRead>(req, false);
  req.payloads.resize(2);
  req.payloads[0].length = req.payloads[1].length = 1;
  checkTimeout<&StorageMessenger::batchRead>(req, false);
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
  req.payloads[1].rdmabuf = net::RDMARemoteBuf(1, 1, {});
  checkTimeout<&StorageMessenger::batchRead>(req, true);
  req.rdmaPull = {Uuid::random(), 1, 1, true};
  // Even a pull ticket must not hide an accidentally exposed legacy buffer.
  checkTimeout<&StorageMessenger::batchRead>(req, true);
  req.payloads[1].rdmabuf = {};
  req.payloads[1].flags = ReadFlags::RDMAPULL;
  checkTimeout<&StorageMessenger::batchRead>(req, false);
  req.rdmaPull = {};
  req.payloads[1].flags = {};
  req.payloads[1].length = 0;
  req.payloads[1].rdmabuf = net::RDMARemoteBuf(1, 0, {});
  checkTimeout<&StorageMessenger::batchRead>(req, true);
}

}  // namespace
}  // namespace hf3fs::storage::client
