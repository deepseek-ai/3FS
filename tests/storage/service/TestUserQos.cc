#include <algorithm>
#include <chrono>
#include <folly/ScopeGuard.h>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageMessenger.h"
#include "common/monitor/Monitor.h"
#include "common/monitor/Sample.h"
#include "common/utils/Size.h"
#include "fbs/storage/Common.h"
#include "storage/service/HotChunkCache.h"
#include "storage/service/StorageServer.h"
#include "storage/service/TopK.h"
#include "storage/service/UserQosLimiter.h"
#include "storage/sync/VerifyWorker.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;
using namespace std::chrono;

constexpr uint32_t kHighPriorityUid = 42;
constexpr uint32_t kSecondUserUid = 44;
constexpr uint32_t kMediumPriorityUid = 43;
constexpr uint32_t kNormalUid = 1000;

// End-to-end tests for the per-disk user QoS (see UserQosLimiter): high-priority uids
// bypass the shared class and per-user budgets; medium uids queue for the
// capacity left by high and in turn charge the low-class buckets; all other uids queue
// for the leftover, bounded per class by medium/low_max_wait_time.
class TestUserQos : public UnitTestFabric, public ::testing::Test {
 protected:
  TestUserQos()
      : UnitTestFabric(SystemSetupConfig{
            512_KB /*chunkSize*/,
            1 /*numChains*/,
            1 /*numReplicas*/,
            1 /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    // The fabric enables VerifyWorker with a 10s interval. Disable verification here
    // to keep its background reads from charging the QoS buckets during timing assertions.
    auto &components = StorageServerHelper::components(*storageServers_.front());
    const_cast<VerifyWorker::Config &>(components.config.verify_worker()).set_enable_verify(false);
  }

  void TearDown() override { tearDownStorageSystem(); }

  UserQosLimiter::Config &qosConfig() {
    auto &components = StorageServerHelper::components(*storageServers_.front());
    return const_cast<UserQosLimiter::Config &>(components.config.storage().user_qos());
  }

  Result<Void> setDiskRule(std::string_view rule) {
    const auto update = fmt::format("[[disk_rules]]\n{}", rule);
    return qosConfig().atomicallyUpdate(std::string_view{update});
  }

  Result<Void> clearDiskRules() { return qosConfig().atomicallyUpdate(std::string_view{"disk_rules = []"}); }

  storage::IOResult writeAs(flat::UserInfo userInfo,
                            storage::ChunkId chunkId,
                            std::span<uint8_t> chunkData,
                            bool failFastIfThrottled = false) {
    auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
    if (!regRes) {
      return storage::IOResult{regRes.error().code()};
    }
    auto ioBuffer = std::move(*regRes);
    auto writeIO = storageClient_->createWriteIO(firstChainId_,
                                                 chunkId,
                                                 0 /*offset*/,
                                                 chunkData.size() /*length*/,
                                                 setupConfig_.chunk_size(),
                                                 &chunkData[0],
                                                 &ioBuffer);
    writeIO.failFastIfBandwidthThrottled = failFastIfThrottled;
    folly::coro::blockingWait(storageClient_->write(writeIO, userInfo, storage::client::WriteOptions()));
    return writeIO.result;
  }

  storage::IOResult readAs(flat::UserInfo userInfo,
                           storage::ChunkId chunkId,
                           std::span<uint8_t> chunkData,
                           bool failFastIfThrottled = false) {
    auto regRes = storageClient_->registerIOBuffer(&chunkData[0], chunkData.size());
    if (!regRes) {
      return storage::IOResult{regRes.error().code()};
    }
    auto ioBuffer = std::move(*regRes);
    auto readIO =
        storageClient_->createReadIO(firstChainId_, chunkId, 0 /*offset*/, chunkData.size(), &chunkData[0], &ioBuffer);
    readIO.failFastIfBandwidthThrottled = failFastIfThrottled;
    folly::coro::blockingWait(storageClient_->read(readIO, userInfo, storage::client::ReadOptions()));
    return readIO.result;
  }
};

class TestUserQosRpcAdmission : public TestUserQos {
 protected:
  void SetUp() override {
    serverConfigs_.resize(setupConfig_.num_storage_nodes());
    for (auto &config : serverConfigs_) {
      config.coroutines_pool_read().uid_qos().set_enabled(true);
      config.coroutines_pool_update().uid_qos().set_enabled(true);
    }
    ASSERT_NO_FATAL_FAILURE(TestUserQos::SetUp());
    auto target = TargetMapHelper::targetMap(*storageServers_.front()).getByChainId({firstChainId_, kInitChainVer()});
    ASSERT_OK(target);
    target_ = (*target)->storageTarget;
    messengerConfig_.set_default_timeout(5_s);
    // The messenger's client snapshots its request options when constructed, so
    // create it only after the budget above is configured.
    messenger_ = std::make_unique<client::StorageMessenger>(messengerConfig_);
    ASSERT_OK(messenger_->start("TestUserQosRpcAdmission"));
  }

  void TearDown() override {
    if (messenger_) {
      messenger_->stopAndJoin();
    }
    target_.reset();
    TestUserQos::TearDown();
  }

  WriteReq writeRequest(uint32_t uid, ChunkId chunkId, uint32_t length = 64) {
    WriteReq req;
    req.userInfo = flat::UserInfo(flat::Uid(uid), flat::Gid(1), "");
    req.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
    req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
    req.payload.key = {{firstChainId_, kInitChainVer()}, chunkId};
    req.payload.updateType = UpdateType::WRITE;
    req.payload.length = length;
    req.payload.chunkSize = setupConfig_.chunk_size();
    req.payload.checksum = ChecksumInfo{ChecksumType::NONE, 0};
    req.payload.inlinebuf.data.assign(length, 0x6B);
    req.payload.flags = UpdateFlags::InlineChunk;
    return req;
  }

  UpdateReq syncingWriteRequest(uint32_t uid, ChunkId chunkId, bool fromResyncWorker) {
    auto write = writeRequest(uid, chunkId, 16_KB);
    write.payload.flags = {};
    write.payload.updateVer = ChunkVer{1};
    UpdateReq req{std::move(write.payload), {}, write.tag, write.retryCount, write.userInfo, write.featureFlags};
    req.options.isSyncing = true;
    req.options.commitChainVer = kInitChainVer();
    req.options.fromResyncWorker = fromResyncWorker;
    return req;
  }

  BatchReadReq readRequest(uint32_t uid, ChunkId chunkId, uint32_t length = 64) {
    BatchReadReq req;
    req.userInfo = flat::UserInfo(flat::Uid(uid), flat::Gid(1), "");
    auto &payload = req.payloads.emplace_back();
    payload.key = {{firstChainId_, kInitChainVer()}, chunkId};
    payload.length = length;
    return req;
  }

  CoTask<IOResult> send(WriteReq req, std::optional<Duration> timeout = std::nullopt) {
    auto address = storageServers_.front()->groups().front()->addressList().front();
    net::UserRequestOptions options;
    options.timeout = timeout;
    serde::Timestamp timestamp;
    auto result =
        co_await messenger_->write(address, req, timeout ? &options : nullptr, timeout ? &timestamp : nullptr);
    if (!result) {
      co_return IOResult{result.error().code()};
    }
    co_return std::move(result->result);
  }

  CoTryTask<UpdateRsp> send(UpdateReq req) {
    auto address = storageServers_.front()->groups().front()->addressList().front();
    co_return co_await messenger_->update(address, req);
  }

  Result<Void> limitWritePool(uint32_t uid, double queueRatio = 1.0) {
    return serverConfigs_.front().coroutines_pool_update().atomicallyUpdate(std::string_view{
        fmt::format("coroutines_num = 2\n[[uid_qos.rules]]\nuids = [{}]\ncoroutine_ratio = 0.5\nqueue_ratio = {:.4f}",
                    uid,
                    queueRatio)});
  }

  void expectUpdatesShareUidSlot(const UpdateReq &first, const UpdateReq &follower, const WriteReq &peer) {
    auto locks = folly::coro::blockingWait(
        target_->lockChunks(std::set<ChunkId>{first.payload.key.chunkId}, "hold replica update RPC slot"));
    auto blocked = send(first).scheduleOn(&requestExe_).start().via(&requestExe_);
    auto pending = decltype(blocked)::makeEmpty();
    auto finish = folly::makeGuard([&] {
      locks.second.clear();
      if (blocked.valid()) blocked.wait();
      if (pending.valid()) pending.wait();
    });
    ASSERT_TRUE(waitForOperation(kChunkLockWaiters));

    pending = send(follower).scheduleOn(&requestExe_).start().via(&requestExe_);
    ASSERT_TRUE(waitForOperation(kRpcQueuePending));
    auto independent = folly::coro::blockingWait(send(peer));
    ASSERT_RESULT_EQ(peer.payload.length, independent.lengthInfo);
    EXPECT_FALSE(blocked.isReady());
    EXPECT_FALSE(pending.isReady());

    locks.second.clear();
    auto completed = std::move(blocked).get();
    ASSERT_OK(completed);
    ASSERT_RESULT_EQ(first.payload.length, completed->result.lengthInfo);
    auto queued = std::move(pending).get();
    ASSERT_OK(queued);
    ASSERT_RESULT_EQ(follower.payload.length, queued->result.lengthInfo);
  }

  static constexpr std::string_view kChunkLockWaiters = "storage.wait_chunk_lock.current";
  static constexpr std::string_view kRpcQueuePending = "common.rpc.keyed_queue.pending";

  int64_t activeOperations(std::string_view name) {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    int64_t waiting = 0;
    for (const auto &sample : samples) {
      if (sample.name == name && sample.isNumber()) {
        waiting += sample.number();
      }
    }
    return waiting;
  }

  bool waitForOperation(std::string_view name, int64_t expected = 1) {
    const auto deadline = steady_clock::now() + seconds(5);
    while (steady_clock::now() < deadline) {
      if (activeOperations(name) == expected) {
        return true;
      }
      std::this_thread::sleep_for(milliseconds(1));
    }
    return false;
  }

  net::Client::Config messengerConfig_;
  // Created in SetUp, after the client budget is configured (see Client.h).
  std::unique_ptr<client::StorageMessenger> messenger_;
  std::shared_ptr<StorageTarget> target_;
};

class TestUserQosFairDispatch : public TestUserQosRpcAdmission {
 protected:
  void SetUp() override {
    serverConfigs_.resize(setupConfig_.num_storage_nodes());
    serverConfigs_.front().storage().user_qos().set_low_fair_queue_depth(1);
    ASSERT_NO_FATAL_FAILURE(TestUserQosRpcAdmission::SetUp());
  }
};

TEST_F(TestUserQosFairDispatch, LocalPersistHoldsSlotForLowReadsAndWrites) {
  ASSERT_OK(setDiskRule("read_iops_per_disk = 1000000\nwrite_iops_per_disk = 1000000"));
  const ChunkId readChunk(43, 1);
  std::vector<uint8_t> data(512_KB, 0x31);
  ASSERT_OK(writeToChunk(firstChainId_, readChunk, data).lengthInfo);

  auto previous = writeRequest(kSecondUserUid, ChunkId{43, 3});
  previous.payload.flags = {};
  ASSERT_RESULT_EQ(previous.payload.length, folly::coro::blockingWait(send(previous)).lengthInfo);

  auto &qos = qosConfig();
  qos.set_low_max_wait_time(Duration::zero());
  qos.set_high_priority_uids(std::set<uint32_t>{kHighPriorityUid});
  qos.set_medium_priority_uids(std::set<uint32_t>{kMediumPriorityUid});
  auto &worker = serverConfigs_.front().storage().write_worker();
  auto restore = fmt::format("commit_threads_per_disk = {}", worker.commit_threads_per_disk());
  // Persist and commit jobs share this worker queue. Stop its consumers while one local write is pending.
  ASSERT_OK(worker.atomicallyUpdate(std::string_view{"commit_threads_per_disk = 0"}));
  auto request = writeRequest(kNormalUid, ChunkId{43, 2});
  request.payload.flags = {};
  auto blocked = send(request).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    EXPECT_TRUE(worker.atomicallyUpdate(std::string_view{restore}));
    if (blocked.valid()) blocked.wait();
  });
  ASSERT_TRUE(waitForOperation("storage.do_persist.current"));

  auto otherWrite = previous;
  otherWrite.payload.key.chunkId = ChunkId{43, 4};
  ++otherWrite.tag.channel.seqnum;
  ++otherWrite.tag.requestId;
  const auto address = storageServers_.front()->groups().front()->addressList().front();
  ASSERT_ERROR(folly::coro::blockingWait(messenger_->write(address, otherWrite)),
               StorageClientCode::kBandwidthThrottled);
  // A rejected dispatch leaves the preceding successful channel result available for replay.
  ++previous.retryCount;
  ASSERT_RESULT_EQ(previous.payload.length, folly::coro::blockingWait(send(previous)).lengthInfo);
  std::vector<uint8_t> buffer(data.size());
  auto read = [&](uint32_t uid) {
    return readAs(flat::UserInfo{flat::Uid(uid), flat::Gid(1), ""}, readChunk, buffer, /*failFastIfThrottled=*/true);
  };
  ASSERT_ERROR(read(kSecondUserUid).lengthInfo, StorageClientCode::kBandwidthThrottled);
  ASSERT_OK(read(kHighPriorityUid).lengthInfo);
  ASSERT_OK(read(kMediumPriorityUid).lengthInfo);

  // The held write slot no longer affects reads once their rate is removed.
  ASSERT_OK(setDiskRule("write_iops_per_disk = 1000000"));
  ASSERT_OK(read(kSecondUserUid).lengthInfo);
  ASSERT_FALSE(blocked.isReady());

  ASSERT_OK(worker.atomicallyUpdate(std::string_view{restore}));
  ASSERT_OK(std::move(blocked).get().lengthInfo);
  ++otherWrite.retryCount;
  ASSERT_RESULT_EQ(otherWrite.payload.length, folly::coro::blockingWait(send(otherWrite)).lengthInfo);
  ASSERT_OK(read(kSecondUserUid).lengthInfo);
  EXPECT_EQ(buffer, data);
}

TEST_F(TestUserQosFairDispatch, UidWaitAndDispatchTimeoutCountAsOneFailedWait) {
  auto &qos = qosConfig();
  ASSERT_OK(setDiskRule("write_iops_per_disk = 10"));
  qos.set_max_user_bandwidth_ratio(0.1);  // One I/O per second for this uid.
  qos.set_burst_seconds(0.0);
  qos.set_low_max_wait_time(2_s);

  auto &worker = serverConfigs_.front().storage().write_worker();
  auto restore = fmt::format("commit_threads_per_disk = {}", worker.commit_threads_per_disk());
  ASSERT_OK(worker.atomicallyUpdate(std::string_view{"commit_threads_per_disk = 0"}));
  auto held = send(writeRequest(kNormalUid, ChunkId{45, 1})).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    EXPECT_TRUE(worker.atomicallyUpdate(std::string_view{restore}));
    held.wait();
  });
  ASSERT_TRUE(waitForOperation("storage.do_persist.current"));

  // The first write consumed the uid's token and holds the disk's sole slot. Holding
  // the second chunk lock lets us observe the uid wait before it can reach dispatch.
  auto request = writeRequest(kNormalUid, ChunkId{45, 2});
  auto locks = folly::coro::blockingWait(
      target_->lockChunks(std::set<ChunkId>{request.payload.key.chunkId}, "observe uid wait"));
  const net::AddressList address = storageServers_.front()->groups().front()->addressList().front();
  auto pending = messenger_->write(address, request).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto unlock = folly::makeGuard([&] {
    locks.second.clear();
    if (pending.valid()) pending.wait();
  });
  ASSERT_TRUE(waitForOperation("storage.qos_wait.current"));
  locks.second.clear();
  auto result = std::move(pending).get();
  ASSERT_ERROR(result, StorageClientCode::kBandwidthThrottled);
  EXPECT_NE(result.error().message().find("fair queue"), std::string_view::npos);
  ASSERT_FALSE(held.isReady());

  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  auto count = [&](std::string_view name) {
    const auto instance = fmt::format("{}-write", kNormalUid);
    int64_t total = 0;
    for (const auto &sample : samples) {
      const auto it = sample.tags.find("instance");
      if (sample.name == name && sample.isNumber() && it != sample.tags.end() && it->second == instance) {
        total += sample.number();
      }
    }
    return total;
  };
  EXPECT_EQ(count("storage.qos_wait.total"), 1);
  EXPECT_EQ(count("storage.qos_wait.fails"), 1);
  EXPECT_EQ(count("storage.qos_wait.bytes"), request.payload.length);
}

class TestUserQosFairDispatchReplication : public TestUserQosFairDispatch {
 protected:
  TestUserQosFairDispatchReplication() {
    setupConfig_.set_num_chains(2);
    setupConfig_.set_num_replicas(2);
    setupConfig_.set_num_storage_nodes(2);
  }
};

TEST_F(TestUserQosFairDispatchReplication, OtherChainUsesSameDiskDuringChunkLockAndForwardWaits) {
  ASSERT_OK(setDiskRule("read_iops_per_disk = 1000000\nwrite_iops_per_disk = 1000000"));
  qosConfig().set_low_max_wait_time(Duration::zero());
  const auto otherChain = VersionedChainId{chainIds_.at(1), kInitChainVer()};
  auto &head = *storageServers_.front();
  auto otherTarget = TargetMapHelper::targetMap(head).getByChainId(otherChain);
  ASSERT_OK(otherTarget);
  ASSERT_TRUE((*otherTarget)->isHead);
  ASSERT_EQ((*otherTarget)->storageTarget->diskIndex(), target_->diskIndex());

  const ChunkId blockedChunk(43, 1);
  auto successor = TargetMapHelper::targetMap(*storageServers_.back()).getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(successor);
  auto lock = [&](StorageTarget &target) {
    return folly::coro::blockingWait(target.lockChunks(std::set<ChunkId>{blockedChunk}, "fair-dispatch-test"));
  };
  auto headLocks = lock(*target_);
  auto successorLocks = lock(*(*successor)->storageTarget);
  auto request = writeRequest(kNormalUid, blockedChunk);
  request.payload.flags = {};
  auto blocked = send(request).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    headLocks.second.clear();
    successorLocks.second.clear();
    if (blocked.valid()) blocked.wait();
  });

  auto checkOtherChain = [&](ChunkId id) {
    auto write = writeRequest(kSecondUserUid, id);
    write.payload.flags = {};  // Store the data on disk so the read also needs a dispatch slot.
    write.payload.key.vChainId = otherChain;
    ASSERT_RESULT_EQ(write.payload.length, folly::coro::blockingWait(send(write)).lengthInfo);
    BatchReadReq read;
    read.userInfo = write.userInfo;
    auto &io = read.payloads.emplace_back();
    io.key = write.payload.key;
    io.length = write.payload.length;
    auto rsp = folly::coro::blockingWait(messenger_->batchRead(head.groups().front()->addressList().front(), read));
    ASSERT_OK(rsp);
    ASSERT_EQ(rsp->results.size(), 1);
    ASSERT_RESULT_EQ(io.length, rsp->results.front().lengthInfo);
    EXPECT_EQ(rsp->results.front().allocatedBuf.data, write.payload.inlinebuf.data);
    EXPECT_FALSE(blocked.isReady());
  };

  ASSERT_TRUE(waitForOperation(kChunkLockWaiters));
  ASSERT_NO_FATAL_FAILURE(checkOtherChain(ChunkId{43, 2}));
  headLocks.second.clear();

  // The head has finished its local update and is waiting for the successor's reply.
  ASSERT_TRUE(waitForOperation("storage.update_remote.current"));
  ASSERT_NO_FATAL_FAILURE(checkOtherChain(ChunkId{43, 3}));
  successorLocks.second.clear();
  ASSERT_RESULT_EQ(request.payload.length, std::move(blocked).get().lengthInfo);
}

class TestUserQosReplicaAdmission : public TestUserQosRpcAdmission {
 protected:
  TestUserQosReplicaAdmission() {
    setupConfig_.set_num_chains(2);
    setupConfig_.set_num_replicas(3);
    setupConfig_.set_num_storage_nodes(3);
  }
};

TEST_F(TestUserQosReplicaAdmission, DisabledReplicaUidReturnsAccessDeniedToWriteCaller) {
  ASSERT_OK(folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId{54, 1}))).lengthInfo);

  auto &forwarding = serverConfigs_.front().reliable_forwarding();
  forwarding.set_retry_first_wait(200_ms);
  forwarding.set_retry_max_wait(500_ms);
  forwarding.set_retry_total_time(500_ms);
  auto &middleQos = serverConfigs_.at(1).coroutines_pool_update().uid_qos();
  const auto rule = fmt::format("[[rules]]\nuids = [{}]\ncoroutine_ratio = 0.0", kResyncWorkerUid.toUnderType());
  ASSERT_OK(middleQos.atomicallyUpdate(std::string_view{rule}));

  const auto address = storageServers_.front()->groups().front()->addressList().front();
  auto response = folly::coro::blockingWait(messenger_->write(address, writeRequest(kNormalUid, ChunkId{54, 2})));
  ASSERT_OK(response);
  ASSERT_ERROR(response->result.lengthInfo, StatusCode::kAccessDenied);
}

TEST_F(TestUserQosReplicaAdmission, ForwardingHoldsUidAndWorkerSlots) {
  constexpr uint32_t kProbeUid = 45;
  auto &middlePool = serverConfigs_.at(1).coroutines_pool_update();
  auto setMiddleUpdateRatio = [&](double ratio) {
    return middlePool.atomicallyUpdate(
        std::string_view{fmt::format("coroutines_num = 2\n"
                                     "[[uid_qos.rules]]\nuids = [{}]\ncoroutine_ratio = {:.1f}\nqueue_ratio = 0.0\n"
                                     "[[uid_qos.rules]]\nuids = [{}]\nqueue_ratio = 0.0",
                                     kResyncWorkerUid.toUnderType(),
                                     ratio,
                                     kProbeUid)});
  };
  ASSERT_OK(setMiddleUpdateRatio(0.5));
  for (auto &config : serverConfigs_) {
    config.reliable_forwarding().set_retry_first_wait(4_s);
    config.reliable_forwarding().set_retry_max_wait(4_s);
  }

  const ChunkId firstChunk(52, 1), peerChunk(52, 2), probeChunk(52, 3);
  const VersionedChainId peerChain{chainIds_.at(1), kInitChainVer()};
  auto &tailMap = TargetMapHelper::targetMap(*storageServers_.back());
  auto tail = tailMap.getByChainId({firstChainId_, kInitChainVer()});
  auto peerTail = tailMap.getByChainId(peerChain);
  ASSERT_OK(tail);
  ASSERT_OK(peerTail);
  ASSERT_TRUE((*tail)->isTail);
  ASSERT_TRUE((*peerTail)->isTail);
  auto firstLocks = folly::coro::blockingWait(
      (*tail)->storageTarget->lockChunks(std::set<ChunkId>{firstChunk}, "hold first tail replica update"));
  auto peerLocks = folly::coro::blockingWait(
      (*peerTail)->storageTarget->lockChunks(std::set<ChunkId>{peerChunk}, "hold peer tail replica update"));
  auto blocked = send(writeRequest(kNormalUid, firstChunk)).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto peer = decltype(blocked)::makeEmpty();
  auto finish = folly::makeGuard([&] {
    firstLocks.second.clear();
    peerLocks.second.clear();
    if (blocked.valid()) blocked.wait();
    if (peer.valid()) peer.wait();
  });
  ASSERT_TRUE(waitForOperation(kChunkLockWaiters));
  ASSERT_TRUE(waitForOperation("storage.update_remote.current", 2));

  // The first forwarding RPC still holds the update UID's only slot.
  const auto middleAddress = storageServers_.at(1)->groups().front()->addressList().front();
  auto probeUpdate = syncingWriteRequest(kProbeUid, probeChunk, /*fromResyncWorker=*/false);
  ASSERT_ERROR(folly::coro::blockingWait(messenger_->update(middleAddress, probeUpdate)), RPCCode::kRequestRefused);

  ASSERT_OK(setMiddleUpdateRatio(1.0));
  auto peerWrite = writeRequest(kSecondUserUid, peerChunk);
  peerWrite.payload.key.vChainId = peerChain;
  peer = send(peerWrite).scheduleOn(&requestExe_).start().via(&requestExe_);
  ASSERT_TRUE(waitForOperation(kChunkLockWaiters, 2));
  ASSERT_TRUE(waitForOperation("storage.update_remote.current", 4));
  // Both forwarding RPCs occupy the middle replica's worker slots.
  auto probeWrite = writeRequest(kProbeUid, probeChunk);
  ASSERT_ERROR(folly::coro::blockingWait(messenger_->write(middleAddress, probeWrite)), RPCCode::kRequestRefused);

  peerLocks.second.clear();
  ASSERT_RESULT_EQ(peerWrite.payload.length, std::move(peer).get().lengthInfo);
  EXPECT_FALSE(blocked.isReady());
  firstLocks.second.clear();
  ASSERT_OK(std::move(blocked).get().lengthInfo);
}

TEST_F(TestUserQosFairDispatch, CopyRetriesSourceThrottleWithSameTag) {
  const ChunkId source(44, 1);
  const ChunkId destination(44, 2);
  std::vector<uint8_t> data(512_KB, 0x37);
  ASSERT_OK(writeToChunk(firstChainId_, source, data).lengthInfo);

  BatchCopyReq request;
  request.userInfo = flat::UserInfo(flat::Uid(kNormalUid), flat::Gid(1), "");
  auto &copy = request.payloads.emplace_back();
  copy.key = {{firstChainId_, kInitChainVer()}, destination};
  copy.chunkSize = setupConfig_.chunk_size();
  copy.sourceChunks.emplace_back(firstChainId_, source, ChunkVer{1}, 0, copy.chunkSize);
  copy.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
  const auto address = storageServers_.front()->groups().front()->addressList().front();

  // One source read consumes hundreds of seconds of budget. A nested retry under
  // the destination lock would outlast the copy RPC's timeout.
  auto &config = qosConfig();
  ASSERT_OK(setDiskRule("read_bytes_per_disk = '1KB'"));
  config.set_low_max_wait_time(Duration::zero());
  std::vector<uint8_t> buffer(data.size());
  ASSERT_OK(readAs(request.userInfo, source, buffer).lengthInfo);
  auto rejected = folly::coro::blockingWait(messenger_->batchCopy(address, request));
  ASSERT_OK(rejected);
  ASSERT_EQ(rejected->results.size(), 1);
  ASSERT_ERROR(rejected->results.front().lengthInfo, StorageClientCode::kBandwidthThrottled);

  ASSERT_OK(clearDiskRules());
  ++copy.retryCount;
  auto retried = folly::coro::blockingWait(messenger_->batchCopy(address, request));
  ASSERT_OK(retried);
  ASSERT_EQ(retried->results.size(), 1);
  ASSERT_RESULT_EQ(copy.chunkSize, retried->results.front().lengthInfo);
  std::fill(buffer.begin(), buffer.end(), 0);
  ASSERT_OK(readAs(request.userInfo, destination, buffer).lengthInfo);
  EXPECT_EQ(buffer, data);
}

class TestUserQosRpcQueue : public TestUserQosRpcAdmission {
 protected:
  void SetUp() override {
    serverConfigs_.resize(setupConfig_.num_storage_nodes());
    auto &pool = serverConfigs_.front().coroutines_pool_update();
    pool.set_queue_size(4);
    ASSERT_OK(pool.uid_qos().atomicallyUpdate(
        std::string_view{fmt::format("[[rules]]\nuids = [{}]\ncoroutine_ratio = 0.5\nqueue_ratio = 0.5", kNormalUid)}));
    ASSERT_NO_FATAL_FAILURE(TestUserQosRpcAdmission::SetUp());
    ASSERT_OK(pool.atomicallyUpdate(std::string_view{"coroutines_num = 3"}));
  }
};

TEST_F(TestUserQosRpcQueue, BackloggedWritesLeaveRoomForAnotherUid) {
  const ChunkId blockedChunk(50, 1);
  auto locks = folly::coro::blockingWait(target_->lockChunks(std::set<ChunkId>{blockedChunk}, "hold write pool slot"));
  auto blocked = send(writeRequest(kNormalUid, blockedChunk)).scheduleOn(&requestExe_).start().via(&requestExe_);
  std::vector<decltype(blocked)> pending;
  auto finish = folly::makeGuard([&] {
    locks.second.clear();
    if (blocked.valid()) blocked.wait();
    for (auto &request : pending) {
      if (request.valid()) request.wait();
    }
  });
  ASSERT_TRUE(waitForOperation(kChunkLockWaiters));

  for (uint32_t i = 0; i < 2; ++i) {
    pending.push_back(
        send(writeRequest(kNormalUid, ChunkId{50, 2 + i})).scheduleOn(&requestExe_).start().via(&requestExe_));
    ASSERT_TRUE(waitForOperation(kRpcQueuePending, pending.size()));
  }

  auto refused = folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId{50, 4})));
  ASSERT_ERROR(refused.lengthInfo, RPCCode::kRequestRefused);
  ASSERT_OK(folly::coro::blockingWait(send(writeRequest(kSecondUserUid, ChunkId{50, 5}))).lengthInfo);
  EXPECT_EQ(activeOperations(kChunkLockWaiters), 1);
  EXPECT_EQ(activeOperations(kRpcQueuePending), 2);
  EXPECT_FALSE(blocked.isReady());
  for (auto &request : pending) {
    EXPECT_FALSE(request.isReady());
  }

  locks.second.clear();
  ASSERT_OK(std::move(blocked).get().lengthInfo);
  for (auto &request : pending) {
    ASSERT_OK(std::move(request).get().lengthInfo);
  }
  EXPECT_EQ(activeOperations(kRpcQueuePending), 0);
}

TEST_F(TestUserQosRpcQueue, ClientDeadlineReclaimsPendingCapacity) {
  const ChunkId blockedChunk(51, 1), expiredChunk(51, 2);
  auto locks = folly::coro::blockingWait(target_->lockChunks(std::set<ChunkId>{blockedChunk}, "hold write pool slot"));
  auto blocked = send(writeRequest(kNormalUid, blockedChunk)).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto pending = decltype(blocked)::makeEmpty();
  auto finish = folly::makeGuard([&] {
    locks.second.clear();
    if (blocked.valid()) blocked.wait();
    if (pending.valid()) pending.wait();
  });
  ASSERT_TRUE(waitForOperation(kChunkLockWaiters));

  pending = send(writeRequest(kNormalUid, expiredChunk), 500_ms).scheduleOn(&requestExe_).start().via(&requestExe_);
  ASSERT_TRUE(waitForOperation(kRpcQueuePending));
  auto expired = std::move(pending).get();
  ASSERT_FALSE(expired.lengthInfo);
  const auto code = expired.lengthInfo.error().code();
  EXPECT_TRUE(code == RPCCode::kRequestExpired || code == RPCCode::kTimeout);
  ASSERT_TRUE(waitForOperation(kRpcQueuePending, 0));
  EXPECT_FALSE(blocked.isReady());

  pending = send(writeRequest(kNormalUid, ChunkId{51, 3})).scheduleOn(&requestExe_).start().via(&requestExe_);
  ASSERT_TRUE(waitForOperation(kRpcQueuePending));
  locks.second.clear();
  ASSERT_OK(std::move(blocked).get().lengthInfo);
  ASSERT_OK(std::move(pending).get().lengthInfo);
  ASSERT_ERROR(target_->queryChunk(expiredChunk), StorageCode::kChunkMetadataNotFound);
}

TEST_F(TestUserQosRpcAdmission, SleepingReadQueuesSameUidAndServesAnotherUid) {
  const net::AddressList address = storageServers_.front()->groups().front()->addressList().front();
  const ChunkId diskChunk(46, 1), inlineChunk(46, 2);
  auto seed = writeRequest(kNormalUid, diskChunk, 4_KB);
  seed.payload.flags = {};
  ASSERT_OK(folly::coro::blockingWait(send(seed)).lengthInfo);
  ASSERT_OK(folly::coro::blockingWait(send(writeRequest(kNormalUid, inlineChunk))).lengthInfo);

  auto &config = serverConfigs_.front();
  ASSERT_OK(config.coroutines_pool_read().atomicallyUpdate(std::string_view{"coroutines_num = 2"}));
  ASSERT_OK(config.coroutines_pool_read().uid_qos().atomicallyUpdate(
      std::string_view{fmt::format("[[rules]]\nuids = [{}]\ncoroutine_ratio = 0.5", kNormalUid)}));
  auto &qos = qosConfig();
  qos.set_max_user_bandwidth_ratio(0.5);
  qos.set_burst_seconds(0.0);
  ASSERT_OK(setDiskRule("read_iops_per_disk = 1"));
  qos.set_low_max_wait_time(5_s);

  // The single-segment read consumes two seconds of this UID's IOPS budget.
  // Its next read sleeps in one of the two read-pool coroutines.
  auto diskRead = readRequest(kNormalUid, diskChunk, 4_KB);
  auto prime = folly::coro::blockingWait(messenger_->batchRead(address, diskRead));
  ASSERT_OK(prime);
  ASSERT_RESULT_EQ(seed.payload.length, prime->results.at(0).lengthInfo);
  auto sleeping = messenger_->batchRead(address, diskRead).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    if (sleeping.valid()) sleeping.wait();
  });
  ASSERT_TRUE(waitForOperation("storage.qos_wait.current"));

  // Inline data needs no disk tokens. The same UID waits for a worker while another UID uses the spare worker.
  auto probe = readRequest(kNormalUid, inlineChunk);
  auto pending = messenger_->batchRead(address, probe).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finishPending = folly::makeGuard([&] {
    if (pending.valid()) pending.wait();
  });
  ASSERT_TRUE(waitForOperation(kRpcQueuePending));
  auto peerProbe = readRequest(kSecondUserUid, inlineChunk);
  auto peer = folly::coro::blockingWait(messenger_->batchRead(address, peerProbe));
  ASSERT_OK(peer);
  ASSERT_RESULT_EQ(64, peer->results.at(0).lengthInfo);
  ASSERT_FALSE(sleeping.isReady());
  EXPECT_FALSE(pending.isReady());
  auto completed = std::move(sleeping).get();
  ASSERT_OK(completed);
  ASSERT_RESULT_EQ(seed.payload.length, completed->results.at(0).lengthInfo);
  auto queued = std::move(pending).get();
  ASSERT_OK(queued);
  ASSERT_RESULT_EQ(64, queued->results.at(0).lengthInfo);
}

TEST_F(TestUserQosRpcAdmission, WritesAndUpdatesSharePoolWhileReadsUseTheirOwnPool) {
  auto &config = serverConfigs_.front();
  ASSERT_OK(config.atomicallyUpdate(
      std::string_view{"use_coroutines_pool_read = false\nuse_coroutines_pool_update = false"}));
  auto &components = StorageServerHelper::components(*storageServers_.front());
  EXPECT_EQ(&components.getCoroutinesPool(StorageSerde<>::batchReadMethodId), &components.readPool);
  EXPECT_EQ(&components.getCoroutinesPool(StorageSerde<>::writeMethodId), &components.writePool);
  EXPECT_EQ(&components.getCoroutinesPool(StorageSerde<>::updateMethodId), &components.writePool);
  const ChunkId readChunk(47, 1), blockedChunk(47, 2);
  ASSERT_OK(folly::coro::blockingWait(send(writeRequest(kNormalUid, readChunk))).lengthInfo);
  auto locks = folly::coro::blockingWait(target_->lockChunks(std::set<ChunkId>{blockedChunk}, "hold write pool slot"));
  auto blocked = send(writeRequest(kNormalUid, blockedChunk)).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    locks.second.clear();
    if (blocked.valid()) blocked.wait();
  });
  ASSERT_TRUE(waitForOperation(kChunkLockWaiters));

  // The running write consumes the originating UID's slot. An update uses the update UID's quota.
  ASSERT_OK(limitWritePool(kNormalUid, /*queueRatio=*/0.0));
  ASSERT_ERROR(folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId{47, 3}))).lengthInfo,
               RPCCode::kRequestRefused);
  auto update = syncingWriteRequest(kNormalUid, ChunkId{47, 4}, /*fromResyncWorker=*/false);
  auto updated = folly::coro::blockingWait(send(update));
  ASSERT_OK(updated);
  ASSERT_RESULT_EQ(update.payload.length, updated->result.lengthInfo);

  const net::AddressList address = storageServers_.front()->groups().front()->addressList().front();
  auto read = readRequest(kNormalUid, readChunk);
  auto response = folly::coro::blockingWait(messenger_->batchRead(address, read));
  ASSERT_OK(response);
  ASSERT_RESULT_EQ(64, response->results.at(0).lengthInfo);
  EXPECT_FALSE(blocked.isReady());

  locks.second.clear();
  ASSERT_OK(std::move(blocked).get().lengthInfo);
}

TEST_F(TestUserQosRpcAdmission, UpdateUidReservationServesQueuedReplicaBeforeWrites) {
  auto &pool = serverConfigs_.front().coroutines_pool_update();
  const auto rules = fmt::format(R"(
    coroutines_num = 2

    [[uid_qos.rules]]
    uids = [{}]
    coroutine_ratio = 0.5
    reserved_coroutine_ratio = 0.5
  )",
                                 kResyncWorkerUid.toUnderType());
  ASSERT_OK(pool.atomicallyUpdate(std::string_view{rules}));

  const ChunkId writeChunk(53, 1), updateChunk(53, 2), queuedWriteChunk(53, 3), queuedUpdateChunk(53, 4);
  auto writeLocks =
      folly::coro::blockingWait(target_->lockChunks(std::set<ChunkId>{writeChunk}, "hold shared write slot"));
  auto updateLocks =
      folly::coro::blockingWait(target_->lockChunks(std::set<ChunkId>{updateChunk}, "hold reserved update slot"));
  auto blockedWrite = send(writeRequest(kNormalUid, writeChunk)).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto queuedWrite = decltype(blockedWrite)::makeEmpty();
  auto first = syncingWriteRequest(kNormalUid, updateChunk, /*fromResyncWorker=*/false);
  auto blockedUpdate = send(first).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto queuedUpdate = decltype(blockedUpdate)::makeEmpty();
  auto finish = folly::makeGuard([&] {
    writeLocks.second.clear();
    updateLocks.second.clear();
    if (blockedWrite.valid()) blockedWrite.wait();
    if (queuedWrite.valid()) queuedWrite.wait();
    if (blockedUpdate.valid()) blockedUpdate.wait();
    if (queuedUpdate.valid()) queuedUpdate.wait();
  });
  ASSERT_TRUE(waitForOperation(kChunkLockWaiters, 2));

  queuedWrite = send(writeRequest(kSecondUserUid, queuedWriteChunk)).scheduleOn(&requestExe_).start().via(&requestExe_);
  ASSERT_TRUE(waitForOperation(kRpcQueuePending));
  auto follower = syncingWriteRequest(kSecondUserUid, queuedUpdateChunk, /*fromResyncWorker=*/false);
  queuedUpdate = send(follower).scheduleOn(&requestExe_).start().via(&requestExe_);
  ASSERT_TRUE(waitForOperation(kRpcQueuePending, 2));

  updateLocks.second.clear();
  auto completed = std::move(blockedUpdate).get();
  ASSERT_OK(completed);
  ASSERT_RESULT_EQ(first.payload.length, completed->result.lengthInfo);
  auto next = std::move(queuedUpdate).get();
  ASSERT_OK(next);
  ASSERT_RESULT_EQ(follower.payload.length, next->result.lengthInfo);
  EXPECT_FALSE(queuedWrite.isReady());
  EXPECT_EQ(activeOperations(kRpcQueuePending), 1);

  writeLocks.second.clear();
  ASSERT_OK(std::move(blockedWrite).get().lengthInfo);
  ASSERT_OK(std::move(queuedWrite).get().lengthInfo);
}

class TestUserQosNonPrimaryGroup : public TestUserQosRpcAdmission {
 protected:
  void SetUp() override {
    serverConfigs_.resize(1);
    auto &base = serverConfigs_.front().base();
    base.groups(0).set_services({"Core"});
    base.groups(1).set_services({"StorageSerde"});
    TestUserQosRpcAdmission::SetUp();
  }
};

TEST_F(TestUserQosNonPrimaryGroup, StorageRpcsUseTheirDedicatedPools) {
  auto &config = serverConfigs_.front();
  const auto readRule = fmt::format("[[rules]]\nuids = [{}]\ncoroutine_ratio = 0.0", kNormalUid);
  const auto writeRule =
      fmt::format("[[rules]]\nuids = [{}, {}]\ncoroutine_ratio = 0.0", kNormalUid, kResyncWorkerUid.toUnderType());
  ASSERT_OK(config.coroutines_pool_read().uid_qos().atomicallyUpdate(std::string_view{readRule}));
  ASSERT_OK(config.coroutines_pool_update().uid_qos().atomicallyUpdate(std::string_view{writeRule}));

  const auto &address = storageServers_.front()->groups().at(1)->addressList().front();
  const ChunkId chunk(47, 5);
  ASSERT_ERROR(folly::coro::blockingWait(messenger_->batchRead(address, readRequest(kNormalUid, chunk))),
               StatusCode::kAccessDenied);
  ASSERT_ERROR(folly::coro::blockingWait(messenger_->write(address, writeRequest(kNormalUid, chunk))),
               StatusCode::kAccessDenied);
  ASSERT_ERROR(folly::coro::blockingWait(messenger_->update(address, syncingWriteRequest(kNormalUid, chunk, false))),
               StatusCode::kAccessDenied);
}

TEST_F(TestUserQosRpcAdmission, RejectionDoesNotChargeBandwidthBudget) {
  ASSERT_OK(limitWritePool(kNormalUid, /*queueRatio=*/0.0));
  auto &config = qosConfig();
  const ChunkId blockedChunk(41, 1);
  auto locks = folly::coro::blockingWait(target_->lockChunks(std::set<ChunkId>{blockedChunk}, "concurrency-test"));
  ASSERT_EQ(activeOperations(kChunkLockWaiters), 0);
  auto blocked = send(writeRequest(kNormalUid, blockedChunk)).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    locks.second.clear();
    if (blocked.valid()) blocked.wait();
  });
  ASSERT_TRUE(waitForOperation(kChunkLockWaiters));

  // Enable QoS only after the first write has passed admission. If the rejected
  // request reached QoS, it would leave 512s of debt in the shared low bucket.
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1KB'"));
  config.set_burst_seconds(0.0);
  config.set_max_debt_seconds(512.0);
  config.set_low_max_wait_time(Duration::zero());
  auto rejected = folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId(41, 2), 512_KB)));
  ASSERT_ERROR(rejected.lengthInfo, RPCCode::kRequestRefused);
  ASSERT_OK(folly::coro::blockingWait(send(writeRequest(kSecondUserUid, ChunkId(41, 3)))).lengthInfo);

  locks.second.clear();
  ASSERT_OK(std::move(blocked).get().lengthInfo);
}

TEST_F(TestUserQosRpcAdmission, ErrorsReleaseWriteRpcSlot) {
  ASSERT_OK(limitWritePool(kNormalUid));
  auto &config = qosConfig();

  // Invalid chunk IDs fail inside handleUpdate, after the write was admitted.
  for (int i = 0; i < 2; ++i) {
    auto rejected = folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId{})));
    ASSERT_ERROR(rejected.lengthInfo, StatusCode::kInvalidArg);
  }
  ASSERT_OK(folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId(42, 1)))).lengthInfo);

  // Disk QoS rejection is another early return after admission to the RPC pool.
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1KB'"));
  config.set_burst_seconds(0.0);
  config.set_max_debt_seconds(512.0);
  config.set_low_max_wait_time(Duration::zero());
  auto budgetWrite = writeRequest(kSecondUserUid, ChunkId(42, 2), 512_KB);
  budgetWrite.payload.flags = UpdateFlags{};
  ASSERT_OK(folly::coro::blockingWait(send(std::move(budgetWrite))).lengthInfo);
  auto rejected = folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId(42, 3))));
  ASSERT_ERROR(rejected.lengthInfo, StorageClientCode::kBandwidthThrottled);
  ASSERT_OK(clearDiskRules());
  ASSERT_OK(folly::coro::blockingWait(send(writeRequest(kNormalUid, ChunkId(42, 3)))).lengthInfo);
}

TEST_F(TestUserQosRpcAdmission, ForegroundReplicationChargesDiskWithoutWaitingForQos) {
  auto &qos = qosConfig();
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1KB'"));
  qos.set_burst_seconds(0.0);
  qos.set_max_debt_seconds(60.0);
  qos.set_low_max_wait_time(Duration::zero());
  for (auto id : {ChunkId{48, 2}, ChunkId{48, 3}}) {
    auto req = syncingWriteRequest(kNormalUid, id, /*fromResyncWorker=*/false);
    auto result = folly::coro::blockingWait(send(req));
    ASSERT_OK(result);
    ASSERT_RESULT_EQ(req.payload.length, result->result.lengthInfo);
  }

  const auto uid = kResyncWorkerUid.toUnderType();
  auto background = syncingWriteRequest(uid, ChunkId{48, 4}, /*fromResyncWorker=*/true);
  ASSERT_ERROR(folly::coro::blockingWait(send(background)), StorageClientCode::kBandwidthThrottled);
}

TEST_F(TestUserQosRpcAdmission, ReplicaUpdatesShareQuotaAcrossOriginatingUids) {
  ASSERT_OK(limitWritePool(kResyncWorkerUid.toUnderType()));
  expectUpdatesShareUidSlot(syncingWriteRequest(kNormalUid, ChunkId{49, 1}, /*fromResyncWorker=*/false),
                            syncingWriteRequest(kSecondUserUid, ChunkId{49, 2}, /*fromResyncWorker=*/false),
                            writeRequest(kNormalUid, ChunkId{49, 3}));
}

TEST_F(TestUserQosRpcAdmission, ResyncWorkersShareUidQuotaAcrossWireVersions) {
  const auto uid = kResyncWorkerUid.toUnderType();
  ASSERT_OK(limitWritePool(uid));
  expectUpdatesShareUidSlot(syncingWriteRequest(uid, ChunkId{49, 1}, /*fromResyncWorker=*/true),
                            syncingWriteRequest(0, ChunkId{49, 2}, /*fromResyncWorker=*/true),
                            writeRequest(kNormalUid, ChunkId{49, 3}));
}

// Normal-priority writes above the per-disk budget are paced to the configured rate.
// Removing the rule disables throttling immediately.
TEST_F(TestUserQos, NormalWritesArePaced) {
  auto &config = qosConfig();
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1MB'"));
  config.set_burst_seconds(0.0);  // no burst: pacing is a clean function of bytes / rate.
  config.set_low_max_wait_time(10_s);

  std::vector<uint8_t> chunkData(512_KB, 0xAB);
  flat::UserInfo normalUser(flat::Uid(kNormalUid), flat::Gid(1), "");

  // 4 x 512KiB against 1MiB/s: the writes after the first are paced ~0.5s apart -> >= ~1.5s.
  auto start = steady_clock::now();
  for (int i = 0; i < 4; ++i) {
    auto result = writeAs(normalUser, ChunkId(1, i), chunkData);
    ASSERT_OK(result.lengthInfo);
  }
  auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_GE(elapsed.count(), 1000);
  ASSERT_LT(elapsed.count(), 8000);

  // Traffic can proceed immediately after removing the rule, even with outstanding debt.
  ASSERT_OK(clearDiskRules());
  start = steady_clock::now();
  auto result = writeAs(normalUser, ChunkId(1, 100), chunkData);
  ASSERT_OK(result.lengthInfo);
  elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_LT(elapsed.count(), 1000);
}

TEST_F(TestUserQos, DeprecatedDiskQosFieldsAreIgnored) {
  auto &config = qosConfig();
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1KB'"));
  config.set_burst_seconds(0.0);
  config.set_low_max_wait_time(Duration::zero());
  config.set_max_debt_seconds(512.0);

  std::vector<uint8_t> chunkData(512_KB, 0xBC);
  flat::UserInfo normalUser(flat::Uid(kNormalUid), flat::Gid(1), "");

  ASSERT_OK(writeAs(normalUser, ChunkId(1, 0), chunkData).lengthInfo);
  ASSERT_OK(config.atomicallyUpdate(std::string_view{"excluded_disk_indices = [0]\nwrite_bytes_per_disk = '1GB'"}));
  ASSERT_ERROR(writeAs(normalUser, ChunkId(1, 1), chunkData, /*failFastIfThrottled=*/true).lengthInfo,
               StorageClientCode::kBandwidthThrottled);
}

TEST_F(TestUserQos, PerUserBandwidthCapSkipsHighPriority) {
  auto &config = qosConfig();
  config.set_high_priority_uids(std::set<uint32_t>{kHighPriorityUid});
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '2MB'"));
  config.set_max_user_bandwidth_ratio(0.5);  // 1 MiB/s per uid.
  config.set_burst_seconds(1.0);
  config.set_low_max_wait_time(Duration::zero());

  std::vector<uint8_t> chunkData(512_KB, 0xBD);
  flat::UserInfo firstUser(flat::Uid(kNormalUid), flat::Gid(1), "");
  flat::UserInfo secondUser(flat::Uid(kSecondUserUid), flat::Gid(1), "");
  flat::UserInfo highUser(flat::Uid(kHighPriorityUid), flat::Gid(1), "");

  ASSERT_OK(writeAs(firstUser, ChunkId(1, 0), chunkData).lengthInfo);
  ASSERT_OK(writeAs(firstUser, ChunkId(1, 1), chunkData).lengthInfo);
  auto throttled = writeAs(firstUser, ChunkId(1, 2), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(throttled.lengthInfo);
  ASSERT_EQ(throttled.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);

  // The first uid exhausting its bucket does not consume the second uid's allowance.
  ASSERT_OK(writeAs(secondUser, ChunkId(2, 0), chunkData, /*failFastIfThrottled=*/true).lengthInfo);

  // High-priority users bypass the per-user cap entirely.
  for (int i = 0; i < 3; ++i) {
    ASSERT_OK(writeAs(highUser, ChunkId(3, i), chunkData, /*failFastIfThrottled=*/true).lengthInfo);
  }
}

// High-priority writes are never delayed, but charge the shared budget so a subsequent
// normal-priority write sees an exhausted bucket and is refused beyond max_wait_time.
TEST_F(TestUserQos, HighPriorityBypassesAndSqueezesNormal) {
  auto &config = qosConfig();
  config.set_high_priority_uids(std::set<uint32_t>{kHighPriorityUid});
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1MB'"));
  config.set_burst_seconds(0.0);
  config.set_max_debt_seconds(3.0);
  config.set_low_max_wait_time(1_s);

  std::vector<uint8_t> chunkData(512_KB, 0xCD);
  flat::UserInfo highUser(flat::Uid(kHighPriorityUid), flat::Gid(1), "");
  flat::UserInfo normalUser(flat::Uid(kNormalUid), flat::Gid(1), "");

  // 8 x 512KiB = 4MiB against 1MiB/s would take ~4s if throttled; high priority sails
  // through unthrottled.
  auto start = steady_clock::now();
  for (int i = 0; i < 8; ++i) {
    auto result = writeAs(highUser, ChunkId(1, i), chunkData);
    ASSERT_OK(result.lengthInfo);
  }
  auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_LT(elapsed.count(), 2000);

  // The shared bucket now carries ~max_debt_seconds (3s) of debt; a normal write would
  // need to wait longer than max_wait_time (1s) and is refused server-side.
  auto result = writeAs(normalUser, ChunkId(2, 0), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(result.lengthInfo);
  ASSERT_EQ(result.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);
}

// Normal-priority reads are paced by the read budget; high-priority reads are not.
TEST_F(TestUserQos, ReadThrottlingRespectsPriority) {
  std::vector<uint8_t> chunkData(512_KB);
  for (size_t i = 0; i < chunkData.size(); ++i) {
    chunkData[i] = uint8_t(i % 251);
  }
  auto writeRes = writeToChunk(firstChainId_, ChunkId(1, 0), chunkData);
  ASSERT_OK(writeRes.lengthInfo);

  auto &config = qosConfig();
  config.set_high_priority_uids(std::set<uint32_t>{kHighPriorityUid});
  ASSERT_OK(setDiskRule("read_bytes_per_disk = '1MB'"));
  config.set_burst_seconds(0.0);
  config.set_low_max_wait_time(10_s);

  flat::UserInfo highUser(flat::Uid(kHighPriorityUid), flat::Gid(1), "");
  flat::UserInfo normalUser(flat::Uid(kNormalUid), flat::Gid(1), "");
  std::vector<uint8_t> readBuf(chunkData.size());

  // 3 x 512KiB normal reads against 1MiB/s: reads after the first are paced ~0.5s apart.
  auto start = steady_clock::now();
  for (int i = 0; i < 3; ++i) {
    auto result = readAs(normalUser, ChunkId(1, 0), readBuf);
    ASSERT_OK(result.lengthInfo);
    ASSERT_EQ(readBuf, chunkData);
  }
  auto elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_GE(elapsed.count(), 800);

  // High-priority reads are never delayed, even with the bucket in debt.
  start = steady_clock::now();
  for (int i = 0; i < 3; ++i) {
    auto result = readAs(highUser, ChunkId(1, 0), readBuf);
    ASSERT_OK(result.lengthInfo);
  }
  elapsed = duration_cast<milliseconds>(steady_clock::now() - start);
  ASSERT_LT(elapsed.count(), 1000);
}

TEST_F(TestUserQos, HotChunkCacheHitsBypassExhaustedReadBudgets) {
  auto &components = StorageServerHelper::components(*storageServers_.front());
  auto &topChunksConfig = const_cast<TopK::Config &>(components.config.top_chunks());
  topChunksConfig.set_sample(1.0);
  topChunksConfig.set_k(16);
  components.topChunks.log(topChunksConfig);

  auto &cacheConfig = const_cast<HotChunkCache::Config &>(components.config.hot_chunk_cache());
  cacheConfig.set_enable(true);
  cacheConfig.set_admission_read_count(1);
  auto &cache = components.hotChunkCache;

  const ChunkId hotChunk(1, 0);
  const ChunkId budgetChunk(1, 1);
  const ChunkId coldChunk(1, 2);
  std::vector<uint8_t> chunkData(512_KB, 0x6D);
  for (auto chunkId : {hotChunk, budgetChunk, coldChunk}) {
    ASSERT_OK(writeToChunk(firstChainId_, chunkId, chunkData).lengthInfo);
  }
  flat::UserInfo normalUser(flat::Uid(kNormalUid), flat::Gid(1), "");
  std::vector<uint8_t> readBuf(chunkData.size());

  // Populate the hot chunk before enabling QoS. Keep other reads out of the cache
  // until testing population below.
  ASSERT_OK(readAs(normalUser, hotChunk, readBuf).lengthInfo);
  ASSERT_EQ(cache.totalEntries(), 1);
  cacheConfig.set_admission_read_count(1000000);

  auto &config = qosConfig();
  ASSERT_OK(setDiskRule("read_bytes_per_disk = '1KB'\nread_iops_per_disk = 1"));
  config.set_max_user_bandwidth_ratio(0.5);
  config.set_burst_seconds(0.0);
  config.set_low_max_wait_time(Duration::zero());

  // The first disk read is admitted immediately and leaves hundreds of seconds
  // of byte-budget debt, so rejection checks do not depend on short timing windows.
  ASSERT_OK(readAs(normalUser, budgetChunk, readBuf, /*failFastIfThrottled=*/true).lengthInfo);
  auto coldResult = readAs(normalUser, coldChunk, readBuf, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(coldResult.lengthInfo);
  ASSERT_EQ(coldResult.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  const auto hitsBefore = cache.hitCount();
  for (int i = 0; i < 3; ++i) {
    std::fill(readBuf.begin(), readBuf.end(), 0);
    auto result = readAs(normalUser, hotChunk, readBuf, /*failFastIfThrottled=*/true);
    ASSERT_OK(result.lengthInfo);
    ASSERT_EQ(*result.lengthInfo, chunkData.size());
    ASSERT_EQ(readBuf, chunkData);
  }
  ASSERT_GE(cache.hitCount(), hitsBefore + 3);

  collector.collectAll(0, samples, false);
  for (const auto &sample : samples) {
    if (sample.name == "storage.qos_wait.total" || sample.name == "storage.qos_wait.bytes" ||
        sample.name == "storage.qos_rejected") {
      ASSERT_EQ(sample.number(), 0) << sample.name;
    }
  }

  // A miss selected for cache population still performs disk IO and must pass QoS.
  cacheConfig.set_admission_read_count(1);
  coldResult = readAs(normalUser, coldChunk, readBuf, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(coldResult.lengthInfo);
  ASSERT_EQ(coldResult.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);
  ASSERT_EQ(cache.totalEntries(), 1);

  // Rejection must release the in-flight population reservation for a later retry.
  ASSERT_OK(clearDiskRules());
  ASSERT_OK(readAs(normalUser, coldChunk, readBuf).lengthInfo);
  ASSERT_EQ(readBuf, chunkData);
  ASSERT_EQ(cache.totalEntries(), 2);
}

// Admitted medium traffic charges both its own budget and the low-class bucket.
TEST_F(TestUserQos, MediumPreferredOverLow) {
  auto &config = qosConfig();
  config.set_medium_priority_uids(std::set<uint32_t>{kMediumPriorityUid});
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1KB'"));
  config.set_burst_seconds(0.0);
  config.set_max_debt_seconds(512.0);
  config.set_medium_max_wait_time(Duration::zero());
  config.set_low_max_wait_time(Duration::zero());

  std::vector<uint8_t> chunkData(512_KB, 0xEF);
  flat::UserInfo mediumUser(flat::Uid(kMediumPriorityUid), flat::Gid(1), "");
  flat::UserInfo lowUser(flat::Uid(kNormalUid), flat::Gid(1), "");

  // An idle bucket admits the first request even with zero burst. Leave 512s of debt
  // in both buckets so disk IO or scheduling cannot drain it between RPCs.
  auto result = writeAs(mediumUser, ChunkId(1, 0), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_OK(result.lengthInfo);
  auto lowResult = writeAs(lowUser, ChunkId(2, 0), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(lowResult.lengthInfo);
  ASSERT_EQ(lowResult.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);

  // Medium is rate-limited too; it cannot bypass its own exhausted bucket.
  result = writeAs(mediumUser, ChunkId(1, 1), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(result.lengthInfo);
  ASSERT_EQ(result.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);
}

TEST_F(TestUserQos, HighPriorityBypassesAndSqueezesMedium) {
  auto &config = qosConfig();
  config.set_high_priority_uids(std::set<uint32_t>{kHighPriorityUid});
  config.set_medium_priority_uids(std::set<uint32_t>{kMediumPriorityUid});
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1KB'"));
  config.set_burst_seconds(0.0);
  config.set_max_debt_seconds(512.0);
  config.set_medium_max_wait_time(Duration::zero());

  std::vector<uint8_t> chunkData(512_KB, 0xEF);
  flat::UserInfo highUser(flat::Uid(kHighPriorityUid), flat::Gid(1), "");
  flat::UserInfo mediumUser(flat::Uid(kMediumPriorityUid), flat::Gid(1), "");

  // Start with an idle medium bucket: only the high-priority write can account for
  // the debt that rejects medium's first request.
  auto result = writeAs(highUser, ChunkId(1, 0), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_OK(result.lengthInfo);
  result = writeAs(mediumUser, ChunkId(2, 0), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(result.lengthInfo);
  ASSERT_EQ(result.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);

  // High priority still bypasses the exhausted bucket.
  result = writeAs(highUser, ChunkId(1, 1), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_OK(result.lengthInfo);
}

// Guaranteed floor: under sustained high-priority saturation, a low uid with a
// configured floor keeps making progress at the floor rate instead of being starved,
// while the floor itself remains rate-limited.
TEST_F(TestUserQos, LowFloorSurvivesHighSaturation) {
  auto &config = qosConfig();
  config.set_high_priority_uids(std::set<uint32_t>{kHighPriorityUid});
  ASSERT_OK(setDiskRule("write_bytes_per_disk = '1MB'"));
  config.set_burst_seconds(0.0);
  config.set_max_debt_seconds(3.0);
  config.set_low_max_wait_time(200_ms);
  config.set_low_guaranteed_bytes_per_disk(1_MB);

  std::vector<uint8_t> chunkData(512_KB, 0x77);
  flat::UserInfo highUser(flat::Uid(kHighPriorityUid), flat::Gid(1), "");
  flat::UserInfo lowUser(flat::Uid(kNormalUid), flat::Gid(1), "");

  // High saturates the shared budget (~2s of debt in the cascaded buckets).
  for (int i = 0; i < 4; ++i) {
    auto result = writeAs(highUser, ChunkId(1, i), chunkData);
    ASSERT_OK(result.lengthInfo);
  }

  // Without the floor this exact write was refused (see
  // HighPriorityBypassesAndSqueezesNormal); with the floor it is admitted at once.
  auto result = writeAs(lowUser, ChunkId(2, 0), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_OK(result.lengthInfo);

  // The floor is still a rate limit: an immediate second low write exceeds it.
  result = writeAs(lowUser, ChunkId(2, 1), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(result.lengthInfo);
  ASSERT_EQ(result.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);
}

// share_read_write_bucket: reads and writes charge the same per-disk buckets, so write
// debt throttles reads (HDD: same spindle). With the flag off they are independent.
TEST_F(TestUserQos, SharedReadWriteBucket) {
  // Write the chunk before enabling QoS budgets.
  std::vector<uint8_t> chunkData(512_KB, 0x5A);
  auto writeRes = writeToChunk(firstChainId_, ChunkId(1, 0), chunkData);
  ASSERT_OK(writeRes.lengthInfo);

  auto &config = qosConfig();
  ASSERT_OK(setDiskRule("read_bytes_per_disk = '1KB'\nwrite_bytes_per_disk = '1KB'\nshare_read_write_bucket = true"));
  config.set_burst_seconds(0.0);
  config.set_low_max_wait_time(Duration::zero());

  flat::UserInfo lowUser(flat::Uid(kNormalUid), flat::Gid(1), "");
  std::vector<uint8_t> readBuf(chunkData.size());

  // The first write is admitted immediately and leaves 512s of debt in the shared
  // (read) bucket. The read must be rejected even if disk IO or scheduling is slow.
  auto result = writeAs(lowUser, ChunkId(1, 1), chunkData);
  ASSERT_OK(result.lengthInfo);
  auto readResult = readAs(lowUser, ChunkId(1, 0), readBuf, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(readResult.lengthInfo);
  ASSERT_EQ(readResult.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);

  // Turn sharing off: the untouched write bucket admits a write immediately, while
  // the read bucket retains the shared-phase debt. No sleep is needed to drain it.
  ASSERT_OK(setDiskRule("read_bytes_per_disk = '1KB'\nwrite_bytes_per_disk = '1KB'"));
  result = writeAs(lowUser, ChunkId(1, 2), chunkData, /*failFastIfThrottled=*/true);
  ASSERT_OK(result.lengthInfo);
  readResult = readAs(lowUser, ChunkId(1, 0), readBuf, /*failFastIfThrottled=*/true);
  ASSERT_FALSE(readResult.lengthInfo);
  ASSERT_EQ(readResult.lengthInfo.error().code(), StorageClientCode::kBandwidthThrottled);
}

// Data reads are additionally reported to one of three per-priority recorders
// (storage.req_read_{high,medium,low}_priority) when user QoS is enabled for reads.
TEST_F(TestUserQos, PerPriorityReadMetrics) {
  auto sumSamples = [](const std::vector<monitor::Sample> &samples, std::string_view name) {
    int64_t sum = 0;
    for (const auto &s : samples) {
      if (s.name == name && s.isNumber()) sum += s.number();
    }
    return sum;
  };
  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();

  // Write the chunk before enabling QoS budgets.
  std::vector<uint8_t> chunkData(512_KB, 0x3C);
  auto writeRes = writeToChunk(firstChainId_, ChunkId(1, 0), chunkData);
  ASSERT_OK(writeRes.lengthInfo);

  auto &config = qosConfig();
  config.set_high_priority_uids(std::set<uint32_t>{kHighPriorityUid});
  config.set_medium_priority_uids(std::set<uint32_t>{kMediumPriorityUid});
  // Enable read QoS with a budget far above the test traffic so nothing is delayed.
  ASSERT_OK(setDiskRule("read_bytes_per_disk = '100GB'"));

  flat::UserInfo highUser(flat::Uid(kHighPriorityUid), flat::Gid(1), "");
  flat::UserInfo mediumUser(flat::Uid(kMediumPriorityUid), flat::Gid(1), "");
  flat::UserInfo lowUser(flat::Uid(kNormalUid), flat::Gid(1), "");
  std::vector<uint8_t> readBuf(chunkData.size());

  // Drain counters accumulated so far.
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  samples.clear();

  for (int i = 0; i < 2; ++i) ASSERT_OK(readAs(highUser, ChunkId(1, 0), readBuf).lengthInfo);
  for (int i = 0; i < 3; ++i) ASSERT_OK(readAs(mediumUser, ChunkId(1, 0), readBuf).lengthInfo);
  ASSERT_OK(readAs(lowUser, ChunkId(1, 0), readBuf).lengthInfo);

  collector.collectAll(0, samples, false);
  ASSERT_EQ(sumSamples(samples, "storage.req_read_high_priority.total"), 2);
  ASSERT_EQ(sumSamples(samples, "storage.req_read_medium_priority.total"), 3);
  ASSERT_EQ(sumSamples(samples, "storage.req_read_low_priority.total"), 1);
  // No in-flight requests remain.
  ASSERT_EQ(sumSamples(samples, "storage.req_read_high_priority.current"), 0);
  ASSERT_EQ(sumSamples(samples, "storage.req_read_medium_priority.current"), 0);
  ASSERT_EQ(sumSamples(samples, "storage.req_read_low_priority.current"), 0);

  // With read QoS disabled the per-priority recorders are not used.
  ASSERT_OK(clearDiskRules());
  samples.clear();
  collector.collectAll(0, samples, false);
  samples.clear();
  ASSERT_OK(readAs(lowUser, ChunkId(1, 0), readBuf).lengthInfo);
  collector.collectAll(0, samples, false);
  ASSERT_EQ(sumSamples(samples, "storage.req_read_low_priority.total"), 0);
  ASSERT_GE(sumSamples(samples, "storage.req_read.total"), 1);
}

}  // namespace
}  // namespace hf3fs::storage
