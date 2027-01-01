#include <algorithm>
#include <chrono>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <iterator>
#include <thread>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/monitor/Monitor.h"
#include "common/net/Client.h"
#include "storage/service/StorageService.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

class RecordingRefreshMgmtdClient : public FakeMgmtdClient {
 public:
  RecordingRefreshMgmtdClient(std::shared_ptr<flat::RoutingInfo> routing, std::string_view reason)
      : FakeMgmtdClient(std::move(routing)),
        reason_(reason) {}

  Result<Void> triggerRoutingInfoRefresh(std::string_view reason) override {
    if (reason == reason_) ++calls;
    return Void{};
  }

  std::atomic<unsigned> calls{};

 private:
  std::string reason_;
};

TEST(TestStorageRoutingRefresh, ForwardFailuresTriggerOneConditionalRefresh) {
  Components::Config config;
  Components components(config);
  auto mgmtd =
      std::make_shared<RecordingRefreshMgmtdClient>(std::make_shared<flat::RoutingInfo>(), "reliable_forward_stale");
  components.mgmtdClient = mgmtd;
  components.refreshRoutingInfoFlag.fetch_add(2);
  components.triggerHeartbeatIfNeed();
  EXPECT_EQ(mgmtd->calls.load(), 1);
  components.triggerHeartbeatIfNeed();
  EXPECT_EQ(mgmtd->calls.load(), 1);
  ++components.refreshRoutingInfoFlag;
  components.triggerHeartbeatIfNeed();
  EXPECT_EQ(mgmtd->calls.load(), 2);
}

class TestIncorrectRoutingInfo : public UnitTestFabric, public ::testing::Test {
 protected:
  TestIncorrectRoutingInfo()
      : UnitTestFabric(SystemSetupConfig{
            128_KB /*chunkSize*/,
            1 /*numChains*/,
            3 /*numReplicas*/,
            3 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    // Use 30s retry budget so transient connect timeouts under CI load don't mask the
    // expected error code (kRoutingVersionMismatch / kRoutingError).
    clientConfig_.retry().set_max_retry_time(30_s);
  }

  void TearDown() override { tearDownStorageSystem(); }

  auto nextChainRouting() {
    auto routing = copyRoutingInfo();
    ++routing->chains.at(firstChainId_).chainVersion;
    ++routing->routingInfoVersion;
    return std::make_shared<hf3fs::client::RoutingInfo>(std::move(routing), SteadyClock::now());
  }

  WriteReq inlineWriteRequest(ChainVer version, ChunkId chunkId) {
    WriteReq req;
    req.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
    req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
    req.payload.key = {{firstChainId_, version}, std::move(chunkId)};
    req.payload.updateType = UpdateType::WRITE;
    req.payload.length = 32;
    req.payload.chunkSize = setupConfig_.chunk_size();
    req.payload.inlinebuf.data.assign(req.payload.length, 0xAB);
    return req;
  }

  UpdateReq readLockRequest(ChainVer chainVer) {
    UpdateReq req;
    req.tag = MessageTag{clientId_, RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
    req.payload.key = {{firstChainId_, chainVer}, ChunkId{13, 1}};
    req.payload.updateType = UpdateType::READ_LOCK;
    return req;
  }
};

TEST_F(TestIncorrectRoutingInfo, ClientWritesToCurrentHeadUseItsChainVersion) {
  auto serverRouting = nextChainRouting();
  const auto headVersion = serverRouting->raw()->chains.at(firstChainId_).chainVersion;
  for (auto &server : storageServers_) {
    ASSERT_OK(TargetMapHelper::targetMap(*server).updateRouting(serverRouting));
  }

  auto &head = StorageServerHelper::components(*storageServers_.front());
  auto recorder = std::make_shared<RecordingRefreshMgmtdClient>(serverRouting->raw(), "chain_version_stale");
  auto original = head.mgmtdClient.exchange(recorder);
  SCOPE_EXIT { head.mgmtdClient.store(std::move(original)); };

  auto *clientMgmtd = dynamic_cast<FakeMgmtdClient *>(mgmtdForClient_.get());
  std::vector<std::pair<ChunkId, std::vector<uint8_t>>> expected;
  for (auto clientVersion : {kInitChainVer(), headVersion}) {
    SCOPED_TRACE(fmt::format("client {}, head {}", clientVersion, headVersion));
    auto routing = copyRoutingInfo();
    routing->routingInfoVersion += clientVersion.toUnderType();
    routing->chains.at(firstChainId_).chainVersion = clientVersion;
    clientMgmtd->setRoutingInfo(routing);
    ASSERT_OK(folly::coro::blockingWait(clientMgmtd->refreshRoutingInfo(false)));

    const auto calls = recorder->calls.load();
    ChunkId chunkId{9, clientVersion.toUnderType()};
    std::vector<uint8_t> data(128, static_cast<uint8_t>(clientVersion.toUnderType()));
    auto written = writeToChunk(firstChainId_, chunkId, data);
    ASSERT_RESULT_EQ(data.size(), written.lengthInfo);
    EXPECT_EQ(written.commitChainVer, headVersion);
    EXPECT_EQ(recorder->calls.load(), calls + (clientVersion != headVersion));

    // The head and its successors must persist the same authoritative version.
    for (auto &server : storageServers_) {
      auto target = TargetMapHelper::targetMap(*server).getByChainId({firstChainId_, headVersion});
      ASSERT_OK(target);
      auto metadata = (*target)->storageTarget->queryChunk(chunkId);
      ASSERT_OK(metadata);
      EXPECT_EQ(metadata->chainVer, headVersion);
    }
    expected.emplace_back(chunkId, std::move(data));
  }

  for (const auto &[chunkId, data] : expected) {
    std::vector<uint8_t> readBack(data.size());
    ASSERT_RESULT_EQ(data.size(), readFromChunk(firstChainId_, chunkId, readBack).lengthInfo);
    EXPECT_EQ(readBack, data);
  }
}

TEST_F(TestIncorrectRoutingInfo, ClientWriteAheadOfHeadRequiresRoutingPublication) {
  auto &head = StorageServerHelper::components(*storageServers_.front());
  auto recorder = std::make_shared<RecordingRefreshMgmtdClient>(copyRoutingInfo(), "chain_version_stale");
  auto original = head.mgmtdClient.exchange(recorder);
  SCOPE_EXIT { head.mgmtdClient.store(std::move(original)); };

  auto newer = nextChainRouting();
  const auto requested = newer->raw()->chains.at(firstChainId_).chainVersion;
  const ChunkId chunkId{10, 1};
  const auto req = inlineWriteRequest(requested, chunkId);
  StorageService service(head.storageOperator);
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper);
  folly::ManualExecutor executor;
  auto pending = service.write(ctx, req).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_TRUE(pending.isReady());
  ASSERT_ERROR(std::move(pending).via(&executor).getVia(&executor), StorageClientCode::kRoutingVersionMismatch);
  EXPECT_EQ(recorder->calls.load(), 1);

  for (auto &server : storageServers_) {
    auto target = TargetMapHelper::targetMap(*server).getByChainId({firstChainId_, kInitChainVer()});
    ASSERT_OK(target);
    ASSERT_ERROR((*target)->storageTarget->queryChunk(chunkId), StorageCode::kChunkMetadataNotFound);
  }

  for (auto &server : storageServers_) {
    ASSERT_OK(TargetMapHelper::targetMap(*server).updateRouting(newer));
  }
  auto rsp = folly::coro::blockingWait(service.write(ctx, req));
  ASSERT_OK(rsp);
  ASSERT_RESULT_EQ(req.payload.length, rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitChainVer, requested);
  EXPECT_EQ(recorder->calls.load(), 1);
}

TEST_F(TestIncorrectRoutingInfo, SuccessorChainRoutingOnForwardedBatch) {
  auto &head = StorageServerHelper::components(*storageServers_.front());
  auto &successor = *storageServers_.at(1);
  auto target = head.targetMap.getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(target);
  auto addrs = (*target)->getSuccessorAddrs();
  ASSERT_OK(addrs);

  auto newer = nextChainRouting();
  const auto &chain = newer->raw()->chains.at(firstChainId_);
  ASSERT_OK(TargetMapHelper::targetMap(successor).updateRouting(newer));
  const VersionedChainId newerVersion{firstChainId_, chain.chainVersion};

  UpdateReq req;
  req.tag = MessageTag{clientId_, RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
  req.payload.updateType = UpdateType::REMOVE;
  req.payload.key = {(*target)->vChainId, ChunkId{11, 1}};
  req.payload.next = std::make_unique<UpdateIO>(req.payload);
  req.payload.next->key.chunkId = ChunkId{11, 2};

  auto rejected = folly::coro::blockingWait(head.messenger.update(*addrs, req));
  ASSERT_OK(rejected);
  ASSERT_ERROR(rejected->result.lengthInfo, StorageClientCode::kRoutingVersionMismatch);
  ASSERT_TRUE(rejected->result.next);
  ASSERT_ERROR(rejected->result.next->lengthInfo, StorageClientCode::kRoutingVersionMismatch);
  EXPECT_EQ(rejected->result.next->next, nullptr);
  ASSERT_TRUE(rejected->chainRouting);
  EXPECT_EQ(*rejected->chainRouting, (ChainRouting{newerVersion, chain.targets}));
  EXPECT_EQ(rejected->tag.requestId, req.tag.requestId);

  // A successor that is behind has no routing to offer and fails the whole RPC.
  auto ahead = req;
  LIST_FOREACH(payload, ahead.payload) { payload->key.vChainId.chainVer = ChainVer{chain.chainVersion + 1}; }
  auto behind = folly::coro::blockingWait(head.messenger.update(*addrs, ahead));
  ASSERT_ERROR(behind, StorageClientCode::kRoutingVersionMismatch);

  auto recorder = std::make_shared<RecordingRefreshMgmtdClient>(copyRoutingInfo(), "successor_chain_version_newer");
  auto original = head.mgmtdClient.exchange(recorder);
  SCOPE_EXIT { head.mgmtdClient.store(std::move(original)); };

  CommitContext commit;
  commit.next = std::make_shared<CommitContext>();
  auto forward = [&] {
    return folly::coro::blockingWait(head.reliableForwarding.doForward(req, 0, **target, commit, (5_s).asMs()));
  };
  auto result = forward();
  ASSERT_ERROR(result.lengthInfo, StorageClientCode::kRoutingVersionMismatch);
  ASSERT_TRUE(result.next);
  ASSERT_ERROR(result.next->lengthInfo, StorageClientCode::kRoutingVersionMismatch);
  EXPECT_EQ(result.next->next, nullptr);
  // The head follows the successor at once and still schedules a refresh for the other chains.
  EXPECT_EQ(recorder->calls.load(), 1);
  EXPECT_EQ(head.targetMap.snapshot()->getChainVersion(firstChainId_), chain.chainVersion);

  // An in-flight forward may still hold the old snapshot after the head catches up.
  auto late = forward();
  ASSERT_ERROR(late.lengthInfo, StorageClientCode::kRoutingVersionMismatch);
  EXPECT_EQ(recorder->calls.load(), 1);
  ASSERT_OK(head.targetMap.updateRouting(newer));
  EXPECT_EQ(head.targetMap.snapshot()->getChainVersion(firstChainId_), chain.chainVersion);
}

TEST_F(TestIncorrectRoutingInfo, UpdateRechecksSuccessorVersionAfterChunkLock) {
  auto &components = StorageServerHelper::components(*storageServers_.back());
  auto target = components.targetMap.getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(target);
  UpdateReq req;
  req.payload.key = {(*target)->vChainId, ChunkId{12, 1}};
  req.payload.updateType = UpdateType::REMOVE;
  auto locks = folly::coro::blockingWait(
      (*target)->storageTarget->lockChunks(std::set<ChunkId>{req.payload.key.chunkId}, "hold for routing update"));

  StorageService service(components.storageOperator);
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper);
  folly::ManualExecutor executor;
  auto pending = service.update(ctx, req).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_FALSE(pending.isReady());

  auto routing = copyRoutingInfo();
  auto &chain = routing->chains.at(firstChainId_);
  ++chain.chainVersion;
  ++routing->routingInfoVersion;
  auto installed =
      components.targetMap.updateRouting(std::make_shared<hf3fs::client::RoutingInfo>(routing, SteadyClock::now()));
  locks.second.clear();
  auto rsp = std::move(pending).via(&executor).getVia(&executor);
  ASSERT_OK(installed);
  ASSERT_OK(rsp);
  ASSERT_ERROR(rsp->result.lengthInfo, StorageClientCode::kRoutingVersionMismatch);
  EXPECT_EQ(rsp->result.next, nullptr);
  ASSERT_TRUE(rsp->chainRouting);
  EXPECT_EQ(rsp->chainRouting->vChainId, (VersionedChainId{firstChainId_, chain.chainVersion}));
}

TEST_F(TestIncorrectRoutingInfo, ChainRoutingFromPeerOverlaysOlderSnapshots) {
  auto &middle = StorageServerHelper::components(*storageServers_.at(1));
  auto base = copyRoutingInfo();
  const auto &members = base->chains.at(firstChainId_).targets;
  ASSERT_EQ(members.size(), 3);
  const auto current = [&] { return middle.targetMap.getByTargetId(members[1].targetId).value(); };
  ASSERT_TRUE(current()->successor);

  // The tail left the chain at the next version.
  ChainRouting routing{{firstChainId_, ChainVer{kInitChainVer() + 1}}, members};
  routing.targets[2].publicState = flat::PublicTargetState::OFFLINE;

  // Chain routing from a peer never takes the local target out of service or changes its chain.
  for (auto state :
       {flat::PublicTargetState::OFFLINE, flat::PublicTargetState::LASTSRV, flat::PublicTargetState::WAITING}) {
    auto rejected = routing;
    rejected.targets[1].publicState = state;
    ASSERT_ERROR(middle.targetMap.updateChainRouting(rejected), StorageClientCode::kRoutingError);
  }
  auto withoutLocalTarget = routing;
  withoutLocalTarget.targets.erase(withoutLocalTarget.targets.begin() + 1);
  ASSERT_ERROR(middle.targetMap.updateChainRouting(withoutLocalTarget), StorageClientCode::kRoutingError);
  // A successor at an unknown location needs a routing snapshot.
  auto unknownSuccessor = routing;
  unknownSuccessor.targets[2] = flat::ChainTargetInfo{};
  unknownSuccessor.targets[2].targetId = TargetId{987654321};
  unknownSuccessor.targets[2].publicState = flat::PublicTargetState::SYNCING;
  ASSERT_ERROR(middle.targetMap.updateChainRouting(unknownSuccessor), StorageClientCode::kRoutingError);
  auto otherChain = routing;
  otherChain.vChainId.chainId = ChainId{firstChainId_ + 1};
  ASSERT_ERROR(middle.targetMap.updateChainRouting(otherChain), StorageClientCode::kRoutingError);
  EXPECT_EQ(current()->vChainId.chainVer, kInitChainVer());
  EXPECT_TRUE(current()->successor);

  ASSERT_OK(middle.targetMap.updateChainRouting(routing));
  ASSERT_OK(middle.targetMap.updateChainRouting(routing));
  auto followed = current();
  EXPECT_EQ(followed->vChainId, routing.vChainId);
  EXPECT_FALSE(followed->successor);
  EXPECT_TRUE(followed->isTail);
  EXPECT_FALSE(followed->isHead);
  EXPECT_EQ(followed->localState, flat::LocalTargetState::UPTODATE);
  ASSERT_TRUE(followed->chainRouting);
  EXPECT_EQ(*followed->chainRouting, routing);
  ASSERT_OK(middle.targetMap.getByChainId(routing.vChainId));
  EXPECT_EQ(middle.targetMap.snapshot()->syncingChains().size(), 0);

  // A snapshot taken before the chain changed must not move the chain back.
  auto older = copyRoutingInfo();
  ++older->routingInfoVersion;
  ASSERT_OK(middle.targetMap.updateRouting(std::make_shared<hf3fs::client::RoutingInfo>(older, SteadyClock::now())));
  EXPECT_EQ(current()->vChainId, routing.vChainId);
  EXPECT_FALSE(current()->successor);
  EXPECT_EQ(current()->chainRouting, followed->chainRouting);

  // Once a snapshot has the chain at a later version, the snapshot decides again.
  auto later = copyRoutingInfo();
  later->routingInfoVersion = flat::RoutingInfoVersion{older->routingInfoVersion + 1};
  auto &laterChain = later->chains.at(firstChainId_);
  laterChain.chainVersion = ChainVer{routing.vChainId.chainVer + 1};
  laterChain.targets[2].publicState = flat::PublicTargetState::SYNCING;
  later->targets.at(members[2].targetId).publicState = flat::PublicTargetState::SYNCING;
  ASSERT_OK(middle.targetMap.updateRouting(std::make_shared<hf3fs::client::RoutingInfo>(later, SteadyClock::now())));
  EXPECT_EQ(current()->vChainId.chainVer, laterChain.chainVersion);
  ASSERT_TRUE(current()->successor);
  EXPECT_EQ(current()->successor->targetInfo.targetId, members[2].targetId);
  EXPECT_EQ(middle.targetMap.snapshot()->syncingChains().size(), 1);

  // The syncing tail turned serving at the version after that.
  ChainRouting serving{{firstChainId_, ChainVer{laterChain.chainVersion + 1}}, members};
  ASSERT_OK(middle.targetMap.updateChainRouting(serving));
  ASSERT_TRUE(current()->successor);
  EXPECT_EQ(current()->successor->targetInfo.publicState, flat::PublicTargetState::SERVING);
  EXPECT_EQ(current()->successor->nodeInfo.app.nodeId, *base->targets.at(members[2].targetId).nodeId);
  EXPECT_EQ(middle.targetMap.snapshot()->syncingChains().size(), 0);
}

TEST_F(TestIncorrectRoutingInfo, UpdateFollowsChainRoutingFromPredecessor) {
  auto &tail = StorageServerHelper::components(*storageServers_.back());
  auto &config = serverConfigs_.back().storage();
  auto newer = nextChainRouting();
  const auto &chain = newer->raw()->chains.at(firstChainId_);
  auto req = readLockRequest(chain.chainVersion);
  auto peerAddress = storageServers_.at(1)->groups().front()->addressList().front();
  auto connection = folly::coro::blockingWait(tail.netClient->ioWorker().acquireTransport(peerAddress.tcp(), 5_s));
  ASSERT_OK(connection);
  auto transport = *connection;
  ASSERT_EQ(transport->peerIP(), peerAddress.toFollyIP());
  auto recorder = std::make_shared<RecordingRefreshMgmtdClient>(copyRoutingInfo(), "chain_version_stale");
  auto original = tail.mgmtdClient.exchange(recorder);
  SCOPE_EXIT { tail.mgmtdClient.store(std::move(original)); };

  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext peer(packet, transport, wrapper);
  ServiceRequestContext ctx;
  folly::ManualExecutor executor;
  auto update = [&](serde::CallContext *callContext) {
    ctx.callContext = callContext;
    auto pending = tail.storageOperator.update(ctx, req, transport).scheduleOn(&executor).start();
    executor.drain();
    return pending;
  };
  auto calls = 0u;
  // A forwarded update never waits for routing.
  auto expectRejected = [&](serde::CallContext *callContext) {
    auto pending = update(callContext);
    ASSERT_TRUE(pending.isReady());
    ASSERT_ERROR(std::move(pending).get(), StorageClientCode::kRoutingVersionMismatch);
    EXPECT_EQ(tail.targetMap.snapshot()->getChainVersion(firstChainId_), kInitChainVer());
    EXPECT_GT(recorder->calls.load(), calls);
    calls = recorder->calls.load();
  };

  expectRejected(&peer);

  // The routing must describe the version the update runs on, and come from a storage peer.
  req.chainRouting = std::make_shared<const ChainRouting>(
      ChainRouting{{firstChainId_, ChainVer{chain.chainVersion + 1}}, chain.targets});
  expectRejected(&peer);
  req.chainRouting =
      std::make_shared<const ChainRouting>(ChainRouting{{firstChainId_, chain.chainVersion}, chain.targets});
  expectRejected(nullptr);
  serde::CallContext noTransport(packet, nullptr, wrapper);
  expectRejected(&noTransport);
  serde::CallContext client(packet, transport, wrapper);
  client.setPeerAccessLevel(net::AccessLevel::kRW);
  expectRejected(&client);

  // With ACLs disabled every connection gets admin access. Only registered storage IPs can supply routing.
  auto unregistered = copyRoutingInfo();
  unregistered->nodes.clear();
  recorder->setRoutingInfo(std::move(unregistered));
  expectRejected(&peer);
  recorder->setRoutingInfo(copyRoutingInfo());
  EXPECT_TRUE(config.follow_peer_chain_routing());
  config.set_follow_peer_chain_routing(false);
  expectRejected(&peer);
  config.set_follow_peer_chain_routing(true);

  auto rsp = update(&peer).via(&executor).getVia(&executor);
  ASSERT_OK(rsp);
  ASSERT_RESULT_EQ(0, rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitChainVer, chain.chainVersion);
  EXPECT_EQ(tail.targetMap.snapshot()->getChainVersion(firstChainId_), chain.chainVersion);
  // This node is still behind on everything else.
  EXPECT_EQ(recorder->calls.load(), calls + 1);

  // Later updates find the chain current.
  req.tag.channel.seqnum = ChannelSeqNum{2};
  ASSERT_OK(update(&peer).via(&executor).getVia(&executor));
  EXPECT_EQ(recorder->calls.load(), calls + 1);
}

TEST_F(TestIncorrectRoutingInfo, OnlineTailAcceptsFirstSyncWriteFromPredecessor) {
  auto &server = *storageServers_.back();
  auto &tailMap = TargetMapHelper::targetMap(server);
  auto offline = nextChainRouting();
  auto &chain = offline->raw()->chains.at(firstChainId_);
  auto &tail = chain.targets.back();
  tail.publicState = flat::PublicTargetState::OFFLINE;
  offline->raw()->targets.at(tail.targetId).publicState = tail.publicState;
  TargetMapHelper::setLocalTargetState(server, flat::LocalTargetState::ONLINE);
  ASSERT_OK(tailMap.updateRouting(offline));
  ASSERT_ERROR(tailMap.getByChainId({firstChainId_, chain.chainVersion}), StorageCode::kTargetStateInvalid);

  // Only the forwarded update supplies the new routing to the tail.
  const VersionedChainId version{firstChainId_, ChainVer{chain.chainVersion + 1}};
  ChainRouting syncing{version, chain.targets};
  syncing.targets.back().publicState = flat::PublicTargetState::SYNCING;
  auto write = inlineWriteRequest(version.chainVer, ChunkId{15, 1});
  UpdateReq update{.payload = write.payload,
                   .options = {.isSyncing = true, .commitChainVer = version.chainVer},
                   .tag = write.tag,
                   .featureFlags = write.featureFlags,
                   .chainRouting = std::make_shared<const ChainRouting>(syncing)};
  update.payload.updateVer = ChunkVer{7};
  auto &predecessor = StorageServerHelper::components(*storageServers_.at(1));
  auto address = server.groups().front()->addressList().front();
  auto rsp = folly::coro::blockingWait(predecessor.messenger.update(address, update));
  ASSERT_OK(rsp);
  ASSERT_RESULT_EQ(update.payload.length, rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitChainVer, version.chainVer);

  auto target = tailMap.getByChainId(version);
  ASSERT_OK(target);
  EXPECT_EQ((*target)->publicState, flat::PublicTargetState::SYNCING);
  EXPECT_EQ((*target)->localState, flat::LocalTargetState::ONLINE);
  ASSERT_TRUE((*target)->chainRouting);
  EXPECT_EQ(*(*target)->chainRouting, syncing);

  BatchReadReq read;
  BITFLAGS_SET(read.featureFlags, FeatureFlags::IGNORE_TARGET_STATE);
  auto &io = read.payloads.emplace_back();
  io.key = update.payload.key;
  io.length = update.payload.length;
  auto readBack = folly::coro::blockingWait(predecessor.messenger.batchRead(address, read));
  ASSERT_OK(readBack);
  ASSERT_EQ(readBack->results.size(), 1);
  ASSERT_RESULT_EQ(io.length, readBack->results.front().lengthInfo);
  EXPECT_EQ(readBack->results.front().commitVer, update.payload.updateVer);
  EXPECT_EQ(readBack->results.front().allocatedBuf.data, update.payload.inlinebuf.data);
}

TEST_F(TestIncorrectRoutingInfo, ExpiredControlRequestsDoNotChangeTargetState) {
  auto &server = *storageServers_.back();
  auto &node = StorageServerHelper::components(server);
  StorageService service(node.storageOperator);
  auto routing = nextChainRouting();
  auto &chain = routing->raw()->chains.at(firstChainId_);
  auto &tail = chain.targets.back();
  const auto targetId = tail.targetId;
  const VersionedChainId version{firstChainId_, chain.chainVersion};
  tail.publicState = flat::PublicTargetState::SYNCING;
  routing->raw()->targets.at(targetId).publicState = tail.publicState;
  TargetMapHelper::setLocalTargetState(server, flat::LocalTargetState::ONLINE);
  ASSERT_OK(node.targetMap.updateRouting(routing));

  serde::MessagePacket<> packet;
  packet.timestamp.emplace().timeout = 1000;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper, RelativeTime::now() - 1_s);
  ASSERT_TRUE(ctx.isExpired());
  OfflineTargetReq offlineReq{.vChainId = version};
  SyncDoneReq syncReq{.vChainId = version};
  ASSERT_ERROR(folly::coro::blockingWait(service.offlineTarget(ctx, offlineReq)), RPCCode::kRequestExpired);
  ASSERT_ERROR(folly::coro::blockingWait(service.syncDone(ctx, syncReq)), RPCCode::kRequestExpired);
  StorageService head(StorageServerHelper::components(*storageServers_.front()).storageOperator);
  GetAllChunkMetadataReq metadataReq{.targetId = chain.targets.front().targetId};
  ASSERT_ERROR(folly::coro::blockingWait(head.getAllChunkMetadata(ctx, metadataReq)), RPCCode::kRequestExpired);
  auto after = node.targetMap.getByTargetId(targetId);
  ASSERT_OK(after);
  EXPECT_EQ((*after)->localState, flat::LocalTargetState::ONLINE);
}

TEST_F(TestIncorrectRoutingInfo, BatchReadChecksOlderAndNewerChainVersions) {
  auto &tail = StorageServerHelper::components(*storageServers_.back());
  auto newer = nextChainRouting();
  const VersionedChainId chain{firstChainId_, newer->raw()->chains.at(firstChainId_).chainVersion};
  const ChunkId chunkId{14, 1};
  std::vector<uint8_t> data(64, 0xAB);
  ASSERT_RESULT_EQ(data.size(), writeToChunk(firstChainId_, chunkId, data).lengthInfo);

  BatchReadReq req;
  BITFLAGS_SET(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT);
  for (auto length : {16u, 32u}) {
    auto &io = req.payloads.emplace_back();
    io.key = {chain, chunkId};
    io.length = length;
  }
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper);
  auto recorder = std::make_shared<RecordingRefreshMgmtdClient>(copyRoutingInfo(), "chain_version_stale");
  auto original = tail.mgmtdClient.exchange(recorder);
  SCOPE_EXIT { tail.mgmtdClient.store(std::move(original)); };

  folly::ManualExecutor executor;
  auto pending = tail.storageOperator.batchRead(req, ctx).scheduleOn(&executor).start();
  executor.drain();
  EXPECT_TRUE(pending.isReady());
  ASSERT_ERROR(std::move(pending).via(&executor).getVia(&executor), StorageClientCode::kRoutingVersionMismatch);
  EXPECT_EQ(recorder->calls.load(), 1);

  auto expectRead = [&] {
    auto rsp = folly::coro::blockingWait(tail.storageOperator.batchRead(req, ctx));
    ASSERT_OK(rsp);
    ASSERT_EQ(rsp->results.size(), req.payloads.size());
    for (size_t i = 0; i < req.payloads.size(); ++i) {
      ASSERT_RESULT_EQ(req.payloads[i].length, rsp->results[i].lengthInfo);
    }
    EXPECT_EQ(recorder->calls.load(), 1);
  };
  auto setRequestVersion = [&](ChainVer version) {
    for (auto &io : req.payloads) io.key.vChainId.chainVer = version;
  };

  ASSERT_OK(tail.targetMap.updateRouting(newer));
  expectRead();

  setRequestVersion(kInitChainVer());
  ASSERT_ERROR(folly::coro::blockingWait(tail.storageOperator.batchRead(req, ctx)),
               StorageClientCode::kRoutingVersionMismatch);
  EXPECT_EQ(recorder->calls.load(), 1);

  serverConfigs_.back().storage().set_batch_read_ignore_chain_version(true);
  expectRead();
  setRequestVersion(ChainVer{chain.chainVer + 1});
  expectRead();
}

TEST_F(TestIncorrectRoutingInfo, ChainVersionChangeWakesForwardRetry) {
  auto &head = StorageServerHelper::components(*storageServers_.front());
  auto &config = serverConfigs_.front().reliable_forwarding();
  config.set_retry_first_wait(10_s);
  config.set_retry_total_time(30_s);
  // Leave the head behind until a routing snapshot arrives.
  serverConfigs_.front().storage().set_follow_peer_chain_routing(false);
  auto target = head.targetMap.getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(target);

  auto newer = nextChainRouting();
  for (size_t i = 1; i < storageServers_.size(); ++i) {
    ASSERT_OK(TargetMapHelper::targetMap(*storageServers_.at(i)).updateRouting(newer));
  }
  auto recorder = std::make_shared<RecordingRefreshMgmtdClient>(copyRoutingInfo(), "successor_chain_version_newer");
  auto original = head.mgmtdClient.exchange(recorder);
  SCOPE_EXIT { head.mgmtdClient.store(std::move(original)); };

  auto req = readLockRequest(kInitChainVer());
  ServiceRequestContext ctx;
  CommitContext commit;
  commit.isReadLock = true;
  folly::ManualExecutor executor;
  auto pending = head.reliableForwarding.forwardWithRetry(ctx, req, *target, commit).scheduleOn(&executor).start();
  // Drive the first mismatched response through to the retry backoff.
  while (!recorder->calls.load() && !pending.isReady()) {
    executor.drive();
  }
  executor.drain();
  EXPECT_EQ(recorder->calls.load(), 1);
  EXPECT_FALSE(pending.isReady());
  auto started = SteadyClock::now();
  auto installed = head.targetMap.updateRouting(newer);
  auto result = std::move(pending).via(&executor).getVia(&executor);
  ASSERT_OK(installed);
  ASSERT_RESULT_EQ(0, result.lengthInfo);
  EXPECT_EQ(result.commitChainVer, newer->raw()->chains.at(firstChainId_).chainVersion);
  EXPECT_LT(SteadyClock::now() - started, std::chrono::seconds(5));
}

TEST_F(TestIncorrectRoutingInfo, ForwardReturnsLastErrorAfterRetryBudget) {
  auto &head = StorageServerHelper::components(*storageServers_.front());
  serverConfigs_.front().reliable_forwarding().set_retry_total_time(1_s);
  // Leave the head behind, so that the successor rejects every attempt.
  serverConfigs_.front().storage().set_follow_peer_chain_routing(false);
  auto target = head.targetMap.getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(target);
  auto newer = nextChainRouting();
  for (size_t i = 1; i < storageServers_.size(); ++i) {
    ASSERT_OK(TargetMapHelper::targetMap(*storageServers_.at(i)).updateRouting(newer));
  }

  auto req = readLockRequest(kInitChainVer());
  ServiceRequestContext ctx;
  // Without this, debug builds abort when the budget is used up. No fault is injected.
  ctx.debugFlags.injectRandomServerError = true;
  CommitContext commit;
  commit.isReadLock = true;
  auto result = folly::coro::blockingWait(head.reliableForwarding.forwardWithRetry(ctx, req, *target, commit));
  ASSERT_ERROR(result.lengthInfo, StorageClientCode::kRoutingVersionMismatch);
}

TEST_F(TestIncorrectRoutingInfo, ForwardDoesNotRetryChecksumMismatch) {
  for (auto &config : serverConfigs_) {
    config.reliable_forwarding().set_retry_total_time(20_s);
    config.verify_worker().set_enable_verify(false);
  }

  // The tail has committed other data for the version that the write gets.
  auto other = inlineWriteRequest(kInitChainVer(), ChunkId{16, 1});
  UpdateReq update{.payload = other.payload, .tag = other.tag, .featureFlags = other.featureFlags};
  update.payload.updateVer = ChunkVer{1};
  update.payload.inlinebuf.data.assign(update.payload.length, 0xCD);
  auto &head = StorageServerHelper::components(*storageServers_.front());
  auto address = storageServers_.back()->groups().front()->addressList().front();
  auto updated = folly::coro::blockingWait(head.messenger.update(address, update));
  ASSERT_OK(updated);
  ASSERT_OK(updated->result.lengthInfo);

  auto write = inlineWriteRequest(kInitChainVer(), other.payload.key.chunkId);
  // Without this, debug builds abort on the mismatch. No fault is injected.
  write.debugFlags.injectRandomServerError = true;
  StorageService service(head.storageOperator);
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper);
  auto started = SteadyClock::now();
  auto rsp = folly::coro::blockingWait(service.write(ctx, write));
  ASSERT_OK(rsp);
  ASSERT_ERROR(rsp->result.lengthInfo, StorageClientCode::kChecksumMismatch);
  EXPECT_LT(SteadyClock::now() - started, std::chrono::seconds(5));

  // The version stays pending on the replicas before the tail.
  for (size_t i = 0; i + 1 < storageServers_.size(); ++i) {
    auto target = TargetMapHelper::targetMap(*storageServers_.at(i)).getByChainId({firstChainId_, kInitChainVer()});
    ASSERT_OK(target);
    auto pending = (*target)->storageTarget->uncommitted();
    ASSERT_OK(pending);
    EXPECT_EQ(*pending, std::vector<ChunkId>{write.payload.key.chunkId});
  }
}

TEST_F(TestIncorrectRoutingInfo, ForwardFollowsChainRoutingFromSuccessor) {
  auto &head = StorageServerHelper::components(*storageServers_.front());
  auto &config = serverConfigs_.front().reliable_forwarding();
  config.set_retry_first_wait(10_s);
  config.set_retry_total_time(30_s);
  auto target = head.targetMap.getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(target);

  auto newer = nextChainRouting();
  const auto newerVersion = newer->raw()->chains.at(firstChainId_).chainVersion;
  for (size_t i = 1; i < storageServers_.size(); ++i) {
    ASSERT_OK(TargetMapHelper::targetMap(*storageServers_.at(i)).updateRouting(newer));
  }

  auto req = readLockRequest(kInitChainVer());
  ServiceRequestContext ctx;
  CommitContext commit;
  commit.isReadLock = true;
  auto started = SteadyClock::now();
  auto result = folly::coro::blockingWait(head.reliableForwarding.forwardWithRetry(ctx, req, *target, commit));
  ASSERT_RESULT_EQ(0, result.lengthInfo);
  EXPECT_EQ(result.commitChainVer, newerVersion);
  EXPECT_EQ(target.value()->vChainId.chainVer, newerVersion);
  EXPECT_EQ(head.targetMap.snapshot()->getChainVersion(firstChainId_), newerVersion);
  EXPECT_LT(SteadyClock::now() - started, std::chrono::seconds(5));
}

TEST_F(TestIncorrectRoutingInfo, ForwardCarriesChainRoutingToSuccessors) {
  for (auto &config : serverConfigs_) {
    config.reliable_forwarding().set_retry_first_wait(10_s);
    config.reliable_forwarding().set_retry_total_time(30_s);
  }
  auto &head = StorageServerHelper::components(*storageServers_.front());

  // Only the head learns the new chain version from mgmtd. Its updates carry the chain routing
  // down the chain, and each successor follows it on the first attempt.
  auto newer = nextChainRouting();
  const auto newerVersion = newer->raw()->chains.at(firstChainId_).chainVersion;
  ASSERT_OK(head.targetMap.updateRouting(newer));
  auto target = head.targetMap.getByChainId({firstChainId_, newerVersion});
  ASSERT_OK(target);

  auto req = readLockRequest(newerVersion);
  ServiceRequestContext ctx;
  CommitContext commit;
  commit.isReadLock = true;
  auto started = SteadyClock::now();
  auto result = folly::coro::blockingWait(head.reliableForwarding.forwardWithRetry(ctx, req, *target, commit));
  ASSERT_RESULT_EQ(0, result.lengthInfo);
  EXPECT_EQ(result.commitChainVer, newerVersion);
  EXPECT_LT(SteadyClock::now() - started, std::chrono::seconds(5));
  for (auto &server : storageServers_) {
    EXPECT_EQ(TargetMapHelper::targetMap(*server).snapshot()->getChainVersion(firstChainId_), newerVersion);
  }
}

TEST_F(TestIncorrectRoutingInfo, UseCachedNodeInfoForSuccessorWithoutNodeId) {
  auto &targetMap = StorageServerHelper::components(*storageServers_.front()).targetMap;
  auto oldSnapshot = targetMap.snapshot();
  auto localTarget = oldSnapshot->getByChainId(VersionedChainId{firstChainId_}, true).value();

  auto newRoutingInfo = copyRoutingInfo();
  auto &chain = newRoutingInfo->chains.at(firstChainId_);
  auto local = std::find_if(chain.targets.begin(), chain.targets.end(), [&](const auto &target) {
    return target.targetId == localTarget->targetId;
  });
  ASSERT_NE(local, chain.targets.end());
  ASSERT_NE(std::next(local), chain.targets.end());
  auto &successor = newRoutingInfo->targets.at(std::next(local)->targetId);
  ASSERT_TRUE(successor.nodeId.has_value());
  successor.nodeId.reset();
  auto expectedChainVersion = flat::ChainVersion(chain.chainVersion + 1);
  chain.chainVersion = expectedChainVersion;
  newRoutingInfo->routingInfoVersion++;

  auto routingInfo = std::make_shared<hf3fs::client::RoutingInfo>(newRoutingInfo, SteadyClock::now());
  ASSERT_OK(targetMap.updateRouting(std::move(routingInfo)));
  auto newSnapshot = targetMap.snapshot();
  ASSERT_NE(newSnapshot, oldSnapshot);
  auto updatedTarget = newSnapshot->getByChainId(VersionedChainId{firstChainId_}, true).value();
  ASSERT_EQ(updatedTarget->vChainId.chainVer, expectedChainVersion);
  ASSERT_OK(updatedTarget->getSuccessorAddrs());
  auto successorAddress = std::find_if(updatedTarget->chainAddresses.begin(),
                                       updatedTarget->chainAddresses.end(),
                                       [&](const auto &address) { return address.targetId == successor.targetId; });
  ASSERT_NE(successorAddress, updatedTarget->chainAddresses.end());
  ASSERT_FALSE(successorAddress->addresses.empty());
}

TEST_F(TestIncorrectRoutingInfo, MgmtdOfflineEmitsOneTargetOfflineEdge) {
  auto &targetMap = StorageServerHelper::components(*storageServers_.front()).targetMap;
  auto currentTarget = targetMap.snapshot()->getByChainId(VersionedChainId{firstChainId_}, true).value();
  auto targetId = currentTarget->targetId;

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  auto routingVersion = copyRoutingInfo()->routingInfoVersion;
  auto applyOfflineRouting = [&]() -> Result<Void> {
    auto routing = copyRoutingInfo();
    auto &chain = routing->chains.at(firstChainId_);
    auto chainTarget = std::find_if(chain.targets.begin(), chain.targets.end(), [&](const auto &target) {
      return target.targetId == targetId;
    });
    if (chainTarget == chain.targets.end()) {
      return makeError(StorageClientCode::kRoutingError, "local target missing from test routing info");
    }
    chainTarget->publicState = flat::PublicTargetState::OFFLINE;
    routing->targets.at(targetId).publicState = flat::PublicTargetState::OFFLINE;
    routing->routingInfoVersion = ++routingVersion;
    return targetMap.updateRouting(
        std::make_shared<hf3fs::client::RoutingInfo>(std::move(routing), SteadyClock::now()));
  };

  ASSERT_OK(applyOfflineRouting());
  ASSERT_EQ(targetMap.snapshot()->getTarget(targetId).value()->localState, flat::LocalTargetState::OFFLINE);
  collector.collectAll(0, samples, false);
  int64_t offlineEvents = 0;
  for (const auto &sample : samples) {
    if (sample.name != "storage.important_event" || !sample.isNumber()) {
      continue;
    }
    auto tags = sample.tags.asMap();
    if (tags["instance"] == "TargetOffline" && tags["tag"] == "mgmtd_routing") {
      offlineEvents += sample.number();
    }
  }
  EXPECT_EQ(offlineEvents, 1);

  samples.clear();
  ASSERT_OK(applyOfflineRouting());
  collector.collectAll(0, samples, false);
  offlineEvents = 0;
  for (const auto &sample : samples) {
    if (sample.name != "storage.important_event" || !sample.isNumber()) {
      continue;
    }
    auto tags = sample.tags.asMap();
    if (tags["instance"] == "TargetOffline") {
      offlineEvents += sample.number();
    }
  }
  EXPECT_EQ(offlineEvents, 0);
}

TEST_F(TestIncorrectRoutingInfo, ClientWriteBatchRechecksHeadAfterChunkLock) {
  auto &head = StorageServerHelper::components(*storageServers_.front());
  StorageService service(head.storageOperator);
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext ctx(packet, nullptr, wrapper);
  auto routing = copyRoutingInfo();

  for (bool keepHead : {true, false}) {
    SCOPED_TRACE(keepHead);
    const auto initial = routing->chains.at(firstChainId_).chainVersion;
    auto target = head.targetMap.getByChainId({firstChainId_, initial});
    ASSERT_OK(target);
    ASSERT_TRUE((*target)->isHead);
    auto req = inlineWriteRequest(initial, ChunkId{initial.toUnderType(), 1});
    req.payload.next = std::make_unique<UpdateIO>(req.payload);
    req.payload.next->key.chunkId = ChunkId{initial.toUnderType(), 2};

    auto locks = folly::coro::blockingWait(
        (*target)->storageTarget->lockChunks(std::set<ChunkId>{req.payload.key.chunkId}, "hold client write"));
    folly::ManualExecutor executor;
    auto pending = service.write(ctx, req).scheduleOn(&executor).start();
    executor.drain();
    EXPECT_FALSE(pending.isReady());

    routing = std::make_shared<flat::RoutingInfo>(*routing);
    ++routing->routingInfoVersion;
    auto &chain = routing->chains.at(firstChainId_);
    ++chain.chainVersion;
    if (!keepHead) std::swap(chain.targets[0], chain.targets[1]);
    auto newer = std::make_shared<hf3fs::client::RoutingInfo>(routing, SteadyClock::now());
    auto installed = head.targetMap.updateRouting(newer);
    locks.second.clear();
    auto rsp = std::move(pending).via(&executor).getVia(&executor);
    ASSERT_OK(installed);
    ASSERT_OK(rsp);
    ASSERT_TRUE(rsp->result.next);
    for (auto *result : {&rsp->result, rsp->result.next.get()}) {
      if (keepHead) {
        ASSERT_RESULT_EQ(req.payload.length, result->lengthInfo);
        EXPECT_EQ(result->commitChainVer, chain.chainVersion);
      } else {
        ASSERT_ERROR(result->lengthInfo, StorageClientCode::kRoutingVersionMismatch);
      }
    }
    if (!keepHead) {
      ASSERT_ERROR(folly::coro::blockingWait(service.write(ctx, req)), StorageClientCode::kRoutingVersionMismatch);
      auto current = inlineWriteRequest(chain.chainVersion, req.payload.key.chunkId);
      ASSERT_ERROR(folly::coro::blockingWait(service.write(ctx, current)), StorageClientCode::kRoutingError);
      LIST_FOREACH(payload, req.payload) {
        ASSERT_ERROR((*target)->storageTarget->queryChunk(payload->key.chunkId), StorageCode::kChunkMetadataNotFound);
      }
    }
  }
}

TEST_F(TestIncorrectRoutingInfo, WriteNotSentToHeadTarget) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  // send write to the second target on chain.
  // kRoutingError is retryable so the client exhausts the full budget.  Use 120s so the
  // final retry attempt always completes (no budget-expiry race with connect timeout).
  clientConfig_.retry().set_max_retry_time(120_s);
  clientConfig_.retry().set_init_wait_time(500_ms);
  clientConfig_.retry().set_max_wait_time(2_s);
  client::WriteOptions options;
  options.targetSelection().set_mode(client::TargetSelectionMode::ManualMode);
  options.targetSelection().set_targetIndex(1);
  auto ioResult = writeToChunk(chainId, chunkId, chunkData, 0, chunkData.size(), options);
  ASSERT_ERROR(ioResult.lengthInfo, StorageClientCode::kRoutingError);
}

TEST_F(TestIncorrectRoutingInfo, RemoveNotSentToHeadTarget) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  // create a test chunk
  auto ioResult = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_RESULT_EQ(chunkData.size(), ioResult.lengthInfo);

  // send remove to the second target on chain.
  // kRoutingError is retryable so the client exhausts the full budget.  Use 120s so the
  // final retry attempt always completes (no budget-expiry race with connect timeout).
  clientConfig_.retry().set_max_retry_time(120_s);
  clientConfig_.retry().set_init_wait_time(500_ms);
  clientConfig_.retry().set_max_wait_time(2_s);
  client::WriteOptions options;
  options.targetSelection().set_mode(client::TargetSelectionMode::ManualMode);
  options.targetSelection().set_targetIndex(1);
  auto removeOp = storageClient_->createRemoveOp(chainId,
                                                 ChunkId(chunkId, 0),
                                                 ChunkId(chunkId, 0xFF),
                                                 1 /*maxNumChunkIdsToProcess*/);
  folly::coro::blockingWait(storageClient_->removeChunks(std::span(&removeOp, 1), flat::UserInfo(), options));
  ASSERT_ERROR(removeOp.result.statusCode, StorageClientCode::kRoutingError);
}

TEST_F(TestIncorrectRoutingInfo, WorkingHeadDetectedAsOffline) {
  auto chainId = firstChainId_;
  ChunkId chunkId(1 /*high*/, 1 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xFF);

  auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
  ASSERT_OK(regRes);
  auto ioBuffer = std::move(*regRes);

  size_t numWriteIOs = 100;
  std::vector<client::WriteIO> writeIOs;

  // create write IOs to one chunk
  for (size_t writeIndex = 0; writeIndex < numWriteIOs; writeIndex++) {
    auto writeIO = storageClient_->createWriteIO(chainId,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkData.size() /*length*/,
                                                 setupConfig_.chunk_size() /*chunkSize*/,
                                                 &chunkData[0],
                                                 &ioBuffer);
    writeIOs.push_back(std::move(writeIO));
  }

  // issue the write requests
  flat::UserInfo dummyUserInfo{};
  auto options = client::WriteOptions();

  std::vector<folly::SemiFuture<folly::Expected<folly::Unit, hf3fs::Status>>> writeTasks;

  for (auto &writeIO : writeIOs) {
    auto writeTask = storageClient_->write(writeIO, dummyUserInfo, options).scheduleOn(&requestExe_).start();
    writeTasks.push_back(std::move(writeTask));
  }

  // set head target to offline state but it's actually working
  auto newRoutingInfo = copyRoutingInfo();
  setTargetOffline(*newRoutingInfo, 0);

  // let all storage servers except the host of head targets know the latest routing info
  for (size_t serverIndex = 1; serverIndex < storageServers_.size(); serverIndex++) {
    auto &storageServer = storageServers_[serverIndex];
    auto client = RoutingStoreHelper::getMgmtdClient(*storageServer);
    auto fakeClient = dynamic_cast<FakeMgmtdClient *>(client.get());
    fakeClient->setRoutingInfo(newRoutingInfo);
    RoutingStoreHelper::refreshRoutingInfo(*storageServer);
  }

  // client does not konw the head is marked offline yet, so let it retry for a short time
  std::this_thread::sleep_for(500_ms);

#if defined(__has_feature)
#if !__has_feature(thread_sanitizer)
  for (auto &writeIO : writeIOs) {
    // some writes are completed but others are still under retry
    if (writeIO.result.lengthInfo) {
      ASSERT_RESULT_EQ(writeIO.length, writeIO.result.lengthInfo);
    } else {
      switch (writeIO.statusCode()) {
        case StorageClientCode::kCommError:
        case StorageClientCode::kTimeout:
        case StorageClientCode::kConnectTimeout:
        case StorageClientCode::kRoutingVersionMismatch:
          XLOGF(INFO, "Write IO {} length info: {}", fmt::ptr(&writeIO), writeIO.result.lengthInfo);
          break;
        default:
          ASSERT_EQ(StorageClientCode::kNotInitialized, writeIO.result.lengthInfo.error().code())
              << fmt::format("Write IO {} length info: {}", fmt::ptr(&writeIO), writeIO.result.lengthInfo);
      }
    }
  }
#endif
#endif

  // let client know the latest routing info
  auto fakeClient = dynamic_cast<FakeMgmtdClient *>(mgmtdForClient_.get());
  fakeClient->setRoutingInfo(newRoutingInfo);
  ASSERT_OK(folly::coro::blockingWait(mgmtdForClient_->refreshRoutingInfo(/*force=*/false)));

  // wait until all write tasks completed
  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(writeTasks)));

  // check all write IOs have succeeded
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

// HeadTarget mode does NOT failover (selectAnyTarget=false), while PreferHead DOES failover.
TEST_F(TestIncorrectRoutingInfo, HeadTargetNoFailoverVsPreferHeadFailsOver) {
  auto chainId = firstChainId_;
  ChunkId chunkId(20 /*high*/, 20 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xCC);

  // Write a chunk so all replicas have data.
  auto writeRes = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(writeRes.lengthInfo);

  // Stop the head server — unreachable but still listed as SERVING in routing info.
  ASSERT_TRUE(stopAndRemoveStorageServer(0));

  // Short retry budget so HeadTarget exhausts quickly; cooldown ensures PreferHead skips the bad target.
  clientConfig_.retry().set_max_retry_time(5_s);
  clientConfig_.retry().set_init_wait_time(100_ms);
  clientConfig_.retry().set_max_wait_time(1_s);
  clientConfig_.retry().set_max_failures_before_failover(1);
  clientConfig_.retry().set_cooldown_secs_after_failure(10);

  // HeadTarget mode: no failover (selectAnyTarget=false), should exhaust retries and fail.
  {
    client::ReadOptions readOptions;
    readOptions.targetSelection().set_mode(client::TargetSelectionMode::HeadTarget);
    std::vector<uint8_t> readBuf(chunkData.size(), 0);
    auto readRes = readFromChunk(chainId, chunkId, readBuf, 0, chunkData.size(), readOptions);
    ASSERT_TRUE(readRes.lengthInfo.hasError())
        << "HeadTarget should NOT failover — expected timeout/error when head is down";
  }

  // PreferHead mode: failover enabled (selectAnyTarget=true), should succeed via alternative target.
  {
    client::ReadOptions readOptions;
    readOptions.targetSelection().set_mode(client::TargetSelectionMode::PreferHead);
    std::vector<uint8_t> readBuf(chunkData.size(), 0);
    auto readRes = readFromChunk(chainId, chunkId, readBuf, 0, chunkData.size(), readOptions);
    ASSERT_OK(readRes.lengthInfo);
    ASSERT_EQ(readBuf, chunkData);
  }
}

// TailTarget mode does NOT failover (selectAnyTarget=false), while PreferTail DOES failover.
TEST_F(TestIncorrectRoutingInfo, TailTargetNoFailoverVsPreferTailFailsOver) {
  auto chainId = firstChainId_;
  ChunkId chunkId(21 /*high*/, 21 /*low*/);
  std::vector<uint8_t> chunkData(setupConfig_.chunk_size(), 0xDD);

  // Write a chunk so all replicas have data.
  auto writeRes = writeToChunk(chainId, chunkId, chunkData);
  ASSERT_OK(writeRes.lengthInfo);

  // Stop the tail server — unreachable but still listed as SERVING in routing info.
  ASSERT_TRUE(stopAndRemoveStorageServer(setupConfig_.num_replicas() - 1));

  // Short retry budget so TailTarget exhausts quickly; cooldown ensures PreferTail skips the bad target.
  clientConfig_.retry().set_max_retry_time(5_s);
  clientConfig_.retry().set_init_wait_time(100_ms);
  clientConfig_.retry().set_max_wait_time(1_s);
  clientConfig_.retry().set_max_failures_before_failover(1);
  clientConfig_.retry().set_cooldown_secs_after_failure(10);

  // TailTarget mode: no failover (selectAnyTarget=false), should exhaust retries and fail.
  {
    client::ReadOptions readOptions;
    readOptions.targetSelection().set_mode(client::TargetSelectionMode::TailTarget);
    std::vector<uint8_t> readBuf(chunkData.size(), 0);
    auto readRes = readFromChunk(chainId, chunkId, readBuf, 0, chunkData.size(), readOptions);
    ASSERT_TRUE(readRes.lengthInfo.hasError())
        << "TailTarget should NOT failover — expected timeout/error when tail is down";
  }

  // PreferTail mode: failover enabled (selectAnyTarget=true), should succeed via alternative target.
  {
    client::ReadOptions readOptions;
    readOptions.targetSelection().set_mode(client::TargetSelectionMode::PreferTail);
    std::vector<uint8_t> readBuf(chunkData.size(), 0);
    auto readRes = readFromChunk(chainId, chunkId, readBuf, 0, chunkData.size(), readOptions);
    ASSERT_OK(readRes.lengthInfo);
    ASSERT_EQ(readBuf, chunkData);
  }
}

}  // namespace
}  // namespace hf3fs::storage
