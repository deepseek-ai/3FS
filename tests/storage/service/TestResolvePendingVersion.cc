#include <algorithm>
#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "client/storage/StorageMessenger.h"
#include "common/net/ib/IBDevice.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

// A replica whose forwarding times out keeps its prepared version, while its successor may still commit it.
// The next write has to resolve that version instead of preparing different data under the same number.
class TestResolvePendingVersion : public UnitTestFabric, public ::testing::Test {
 protected:
  using Bytes = std::vector<uint8_t>;

  static constexpr uint32_t kChunkSize = 4096;
  static constexpr size_t kHead = 0;
  static constexpr size_t kMiddle = 1;
  static constexpr size_t kTail = 2;
  static constexpr size_t kNumReplicas = 3;
  // Forwarding budgets for an attempt that has to fail and for one that has to succeed.
  const Duration kGiveUpSoon = 2_s;
  const Duration kPatient = 30_s;

  TestResolvePendingVersion()
      : UnitTestFabric(SystemSetupConfig{
            kChunkSize,
            1 /*numChains*/,
            kNumReplicas,
            kNumReplicas /*numStorageNodes*/,
            {folly::fs::temp_directory_path()} /*dataPaths*/,
        }) {}

  void SetUp() override {
    // Payloads are inline and servers listen on loopback TCP by default, so no RDMA device is needed.
    // Initialize the devices if there are any, as later suites in this process expect.
    if (hasRdmaDevice()) {
      ASSERT_NO_FATAL_FAILURE(net::test::SetupIB::SetUpTestSuite());
    }

    // The fabric keeps entries that already exist and does not override the network type.
    serverConfigs_.resize(kNumReplicas);
    for (auto &config : serverConfigs_) {
      config.base().groups(0).set_network_type(networkType_);
      config.base().groups(1).set_network_type(net::Address::LOCAL);
    }
    ASSERT_TRUE(setUpStorageSystem());
    ASSERT_EQ(storageServers_.size(), kNumReplicas);

    for (size_t i = 0; i < kNumReplicas; ++i) {
      // Replicas diverge on purpose. Keep the background verification away from them.
      serverConfigs_[i].verify_worker().set_enable_verify(false);
      ASSERT_OK(StorageServerHelper::components(*storageServers_[i]).verifyWorker.stopAndJoin());
      auto target = TargetMapHelper::targetMap(*storageServers_[i]).getByChainId({firstChainId_, kInitChainVer()});
      ASSERT_OK(target);
      ASSERT_EQ((*target)->isHead, i == kHead);
      targets_.push_back((*target)->storageTarget);
    }

    // Each attempt of the head gets enough time to reach the lock it should wait for, even on a slow machine.
    serverConfigs_[kHead].reliable_forwarding().set_retry_first_wait(1_s);
    serverConfigs_[kHead].storage().set_resolve_pending_update_timeout(kPatient);

    // An attempt of the head that arrives after it gave up must not commit what a test wants to keep pending.
    serverConfigs_[kHead].reliable_forwarding().set_enable_write_rdma_buffer_check(true);

    messenger_ = std::make_unique<client::StorageMessenger>(messengerConfig_);
    ASSERT_OK(messenger_->start("TestMsgr"));
  }

  void TearDown() override {
    if (messenger_) {
      messenger_->stopAndJoin();
    }
    targets_.clear();
    tearDownStorageSystem();
  }

  static bool hasRdmaDevice() {
    int numDevices = 0;
    if (auto *devices = ibv_get_device_list(&numDevices)) {
      ibv_free_device_list(devices);
    }
    return numDevices > 0;
  }

  static MessageTag newTag() {
    return MessageTag{ClientId::random(), RequestId{1}, UpdateChannel{ChannelId{1}, ChannelSeqNum{1}}};
  }

  static ChecksumInfo checksumOf(const Bytes &data) {
    return ChecksumInfo::create(ChecksumType::CRC32C, data.data(), data.size());
  }

  net::Address address(size_t replica) const {
    return storageServers_[replica]->groups().front()->addressList().front();
  }

  void setForwardingBudget(size_t replica, Duration budget) {
    serverConfigs_[replica].reliable_forwarding().set_retry_total_time(budget);
  }

  UpdateIO writeIO(const Bytes &data, uint32_t offset) const {
    UpdateIO io;
    io.key = {{firstChainId_, kInitChainVer()}, chunkId_};
    io.updateType = UpdateType::WRITE;
    io.offset = offset;
    io.length = data.size();
    io.chunkSize = kChunkSize;
    io.checksum = checksumOf(data);
    io.inlinebuf.data.assign(data.begin(), data.end());
    return io;
  }

  // Nothing is injected with a zero injection point count. The flag only keeps the expected forwarding
  // timeouts and checksum errors from aborting a debug build.
  static DebugFlags tolerateErrors() {
    DebugFlags flags;
    flags.injectRandomClientError = true;
    return flags;
  }

  // Client write to the head.
  Result<WriteRsp> write(const Bytes &data, const MessageTag &tag, uint32_t offset = 0, uint32_t retryCount = 0) {
    WriteReq req;
    req.payload = writeIO(data, offset);
    req.tag = tag;
    req.retryCount = retryCount;
    req.debugFlags = tolerateErrors();
    return send(req);
  }

  Result<WriteRsp> send(const WriteReq &req, size_t replica = kHead) {
    net::UserRequestOptions options;
    options.timeout = 60_s;
    return folly::coro::blockingWait(messenger_->write(address(replica), req, &options));
  }

  // The update the head forwards to the middle replica.
  Result<UpdateRsp> forwardToMiddle(const Bytes &data, const MessageTag &tag, ChunkVer updateVer) {
    UpdateReq req;
    req.payload = writeIO(data, 0);
    req.payload.updateVer = updateVer;
    req.tag = tag;
    req.retryCount = 1;
    req.debugFlags = tolerateErrors();
    net::UserRequestOptions options;
    options.timeout = 60_s;
    return folly::coro::blockingWait(messenger_->update(address(kMiddle), req, &options));
  }

  auto lockChunk(size_t replica, folly::coro::Baton &baton) {
    auto guard = std::make_optional(targets_[replica]->lockChunk(baton, chunkId_, "test"));
    folly::coro::blockingWait(guard->lock());
    return guard;
  }

  // Make the replica refuse every update of this channel before it touches the chunk.
  auto lockChannel(size_t replica, folly::coro::Baton &baton, const MessageTag &tag) {
    return std::make_optional(
        targets_[replica]->tryLockChannel(baton, fmt::format("{}:{}", tag.clientId, tag.channel.id)));
  }

  // Prepare a batch that writes the pending content to all these chunks, and that no successor ever sees.
  void failBatchBeforeSuccessor(const std::vector<ChunkId> &chunkIds,
                                const MessageTag &tag,
                                size_t expectedUncommitted = 0) {
    WriteReq batch;
    batch.payload = writeIO(pending_, 0);
    batch.payload.key.chunkId = chunkIds.front();
    auto *last = &batch.payload;
    for (size_t i = 1; i < chunkIds.size(); ++i) {
      auto io = writeIO(pending_, 0);
      io.key.chunkId = chunkIds[i];
      last->next = std::make_unique<UpdateIO>(std::move(io));
      last = last->next.get();
    }
    batch.tag = tag;
    batch.debugFlags = tolerateErrors();
    setForwardingBudget(kHead, kGiveUpSoon);
    folly::coro::Baton baton;
    auto guard = lockChannel(kMiddle, baton, tag);
    ASSERT_TRUE(guard->locked());
    auto rsp = send(batch);
    ASSERT_OK(rsp);
    ASSERT_TRUE(rsp->result.lengthInfo.hasError());
    setForwardingBudget(kHead, kPatient);
    auto uncommitted = targets_[kHead]->uncommitted();
    ASSERT_OK(uncommitted);
    ASSERT_EQ(uncommitted->size(), std::max(chunkIds.size(), expectedUncommitted));
  }

  void expectCommitted(size_t replica, ChunkVer version, const Bytes &content) {
    SCOPED_TRACE(fmt::format("replica {}", replica));
    auto metadata = targets_[replica]->queryChunk(chunkId_);
    ASSERT_OK(metadata);
    EXPECT_EQ(metadata->commitVer, version);
    EXPECT_EQ(metadata->size, content.size());
    EXPECT_TRUE(metadata->checksum() == checksumOf(content));
  }

  template <typename Predicate>
  static void waitUntil(Predicate &&done) {
    for (auto deadline = SteadyClock::now() + std::chrono::seconds(30); !done() && SteadyClock::now() < deadline;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  void waitCommitted(size_t replica, ChunkVer version, const Bytes &content) {
    waitUntil([&] {
      auto metadata = targets_[replica]->queryChunk(chunkId_);
      return metadata && metadata->commitVer >= version;
    });
    ASSERT_NO_FATAL_FAILURE(expectCommitted(replica, version, content));
  }

  // Version 1 is still the committed one, and a later version is prepared.
  void expectPending(size_t replica) {
    ASSERT_NO_FATAL_FAILURE(expectCommitted(replica, ChunkVer{1}, base_));
    ASSERT_RESULT_EQ(std::vector<ChunkId>{chunkId_}, targets_[replica]->uncommitted());
  }

  void expectConverged(ChunkVer version, const Bytes &content) {
    auto head = targets_[kHead]->queryChunk(chunkId_);
    ASSERT_OK(head);
    for (size_t i = 0; i < kNumReplicas; ++i) {
      ASSERT_NO_FATAL_FAILURE(expectCommitted(i, version, content));
      ASSERT_RESULT_EQ(std::vector<ChunkId>{}, targets_[i]->uncommitted());
      auto metadata = targets_[i]->queryChunk(chunkId_);
      ASSERT_OK(metadata);
      EXPECT_EQ(metadata->etag, head->etag) << "replica " << i;
    }
  }

  void writeBase() {
    auto rsp = write(base_, newTag());
    ASSERT_OK(rsp);
    ASSERT_OK(rsp->result.lengthInfo);
    ASSERT_EQ(rsp->result.commitVer, ChunkVer{1});
    ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{1}, base_));
  }

  // The head gives up while the middle replica, whose budget is longer, is still forwarding. Version 2 then
  // commits everywhere but on the head.
  void leaveHeadBehind(const MessageTag &tag) {
    ASSERT_NO_FATAL_FAILURE(writeBase());
    setForwardingBudget(kHead, kGiveUpSoon);
    {
      folly::coro::Baton baton;
      auto guard = lockChunk(kTail, baton);
      auto rsp = write(pending_, tag);
      ASSERT_OK(rsp);
      ASSERT_TRUE(rsp->result.lengthInfo.hasError());
      ASSERT_NO_FATAL_FAILURE(expectPending(kHead));
    }
    ASSERT_NO_FATAL_FAILURE(waitCommitted(kTail, ChunkVer{2}, pending_));
    ASSERT_NO_FATAL_FAILURE(waitCommitted(kMiddle, ChunkVer{2}, pending_));
    ASSERT_NO_FATAL_FAILURE(expectPending(kHead));
    setForwardingBudget(kHead, kPatient);
  }

  // No successor ever sees version 2.
  void failBeforeSuccessor(const MessageTag &tag) {
    ASSERT_NO_FATAL_FAILURE(writeBase());
    setForwardingBudget(kHead, kGiveUpSoon);
    {
      folly::coro::Baton baton;
      auto guard = lockChannel(kMiddle, baton, tag);
      ASSERT_TRUE(guard->locked());
      auto rsp = write(pending_, tag);
      ASSERT_OK(rsp);
      ASSERT_TRUE(rsp->result.lengthInfo.hasError());
    }
    ASSERT_NO_FATAL_FAILURE(expectPending(kHead));
    for (auto replica : {kMiddle, kTail}) {
      ASSERT_NO_FATAL_FAILURE(expectCommitted(replica, ChunkVer{1}, base_));
      ASSERT_RESULT_EQ(std::vector<ChunkId>{}, targets_[replica]->uncommitted());
    }
    setForwardingBudget(kHead, kPatient);
  }

  // Both the head and the middle replica have version 2 pending, and only the tail has committed it.
  void commitOnlyTail(const MessageTag &tag) {
    ASSERT_NO_FATAL_FAILURE(failBeforeSuccessor(tag));
    setForwardingBudget(kMiddle, kGiveUpSoon);
    {
      folly::coro::Baton baton;
      auto guard = lockChunk(kTail, baton);
      // The last attempt of the head can still hold the channel on the middle replica for a moment.
      waitUntil([&] {
        auto rsp = forwardToMiddle(pending_, tag, ChunkVer{2});
        return !rsp.hasError() || rsp.error().code() != StorageCode::kChannelIsLocked;
      });
      ASSERT_NO_FATAL_FAILURE(expectPending(kMiddle));
    }
    ASSERT_NO_FATAL_FAILURE(waitCommitted(kTail, ChunkVer{2}, pending_));
    ASSERT_NO_FATAL_FAILURE(expectPending(kMiddle));
    ASSERT_NO_FATAL_FAILURE(expectPending(kHead));
    setForwardingBudget(kMiddle, kPatient);
  }

  net::Address::Type networkType_ = net::Address::LOCAL;
  const ChunkId chunkId_{0x532, 1};
  const Bytes base_ = Bytes(kChunkSize, 0x11);
  const Bytes pending_ = Bytes(kChunkSize, 0x22);
  const Bytes next_ = Bytes(kChunkSize, 0x33);

  net::Client::Config messengerConfig_;
  std::unique_ptr<client::StorageMessenger> messenger_;
  std::vector<std::shared_ptr<StorageTarget>> targets_;
};

TEST_F(TestResolvePendingVersion, OverwriteAfterSuccessorCommitted) {
  ASSERT_NO_FATAL_FAILURE(leaveHeadBehind(newTag()));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

// The new version has to be built on the resolved one, not on the version the head had committed.
TEST_F(TestResolvePendingVersion, PartialWriteAfterSuccessorCommitted) {
  ASSERT_NO_FATAL_FAILURE(leaveHeadBehind(newTag()));

  constexpr uint32_t kOffset = kChunkSize / 2;
  const Bytes suffix(kChunkSize - kOffset, 0x33);
  auto expected = pending_;
  std::copy(suffix.begin(), suffix.end(), expected.begin() + kOffset);

  auto rsp = write(suffix, newTag(), kOffset);
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, expected));
}

// A retry of the pending request completes that request. It is not applied again as another version.
TEST_F(TestResolvePendingVersion, RetryAfterSuccessorCommitted) {
  const auto tag = newTag();
  ASSERT_NO_FATAL_FAILURE(leaveHeadBehind(tag));

  auto retry = write(pending_, tag, 0, 1 /*retryCount*/);
  ASSERT_OK(retry);
  ASSERT_OK(retry->result.lengthInfo);
  EXPECT_EQ(retry->result.commitVer, ChunkVer{2});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{2}, pending_));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

// The client of the pending write retries it after a newer write. The old content must not come back.
TEST_F(TestResolvePendingVersion, RetryAfterNewerWrite) {
  const auto tag = newTag();
  ASSERT_NO_FATAL_FAILURE(leaveHeadBehind(tag));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));

  auto retry = write(pending_, tag, 0, 1 /*retryCount*/);
  ASSERT_OK(retry);
  ASSERT_OK(retry->result.lengthInfo);
  EXPECT_EQ(retry->result.commitVer, ChunkVer{2});
  EXPECT_TRUE(retry->result.checksum == checksumOf(pending_));
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

// A batch commits atomically. Overwriting one of its chunks has to complete the other one as well.
TEST_F(TestResolvePendingVersion, OverwriteOneChunkOfPendingBatch) {
  const ChunkId other{0x532, 2};
  ASSERT_NO_FATAL_FAILURE(writeBase());

  ASSERT_NO_FATAL_FAILURE(failBatchBeforeSuccessor({chunkId_, other}, newTag()));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
  for (const auto &target : targets_) {
    auto metadata = target->queryChunk(other);
    ASSERT_OK(metadata);
    EXPECT_EQ(metadata->commitVer, ChunkVer{1});
    EXPECT_TRUE(metadata->checksum() == checksumOf(pending_));
  }
}

// The successors have already removed the chunk, so the next write starts at version 1 again.
TEST_F(TestResolvePendingVersion, WriteAfterPendingRemove) {
  ASSERT_NO_FATAL_FAILURE(writeBase());
  WriteReq remove;
  remove.payload.key = {{firstChainId_, kInitChainVer()}, chunkId_};
  remove.payload.updateType = UpdateType::REMOVE;
  remove.tag = newTag();
  remove.debugFlags = tolerateErrors();
  setForwardingBudget(kHead, kGiveUpSoon);
  {
    folly::coro::Baton baton;
    auto guard = lockChunk(kTail, baton);
    auto rsp = send(remove);
    ASSERT_OK(rsp);
    ASSERT_TRUE(rsp->result.lengthInfo.hasError());
  }
  setForwardingBudget(kHead, kPatient);
  for (auto replica : {kTail, kMiddle}) {
    waitUntil([&] { return targets_[replica]->queryChunk(chunkId_).hasError(); });
    ASSERT_ERROR(targets_[replica]->queryChunk(chunkId_), StorageCode::kChunkMetadataNotFound);
  }
  ASSERT_NO_FATAL_FAILURE(expectPending(kHead));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{1});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{1}, next_));
}

// A new write is refused while the pending one cannot be settled, and the pending one is not lost.
TEST_F(TestResolvePendingVersion, FailedResolutionKeepsPendingVersion) {
  ASSERT_NO_FATAL_FAILURE(failBeforeSuccessor(newTag()));
  serverConfigs_[kHead].storage().set_resolve_pending_update_timeout(1_s);
  {
    folly::coro::Baton baton;
    auto guard = lockChunk(kTail, baton);
    auto rsp = write(next_, newTag());
    ASSERT_OK(rsp);
    ASSERT_TRUE(rsp->result.lengthInfo.hasError());
    ASSERT_NO_FATAL_FAILURE(expectPending(kHead));
  }
  serverConfigs_[kHead].storage().set_resolve_pending_update_timeout(kPatient);

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

TEST_F(TestResolvePendingVersion, OverwriteBeforeSuccessorCommitted) {
  ASSERT_NO_FATAL_FAILURE(failBeforeSuccessor(newTag()));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

TEST_F(TestResolvePendingVersion, OverwriteAfterOnlyTailCommitted) {
  ASSERT_NO_FATAL_FAILURE(commitOnlyTail(newTag()));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

// A retry fails for lack of space. The version still has to be kept, since the tail has committed it.
TEST_F(TestResolvePendingVersion, RetryRejectedAfterOnlyTailCommitted) {
  const auto tag = newTag();
  ASSERT_NO_FATAL_FAILURE(commitOnlyTail(tag));

  auto &full = StorageServerHelper::components(*storageServers_[kMiddle]);
  ASSERT_OK(full.checkWorker.stopAndJoin());
  ASSERT_OK(full.allocateWorker.stopAndJoin());
  auto &engine = *full.storageTargets.engines().at(targets_[kMiddle]->diskIndex());
  engine.set_allow_to_allocate(false);
  WriteReq req;
  req.payload = writeIO(pending_, 0);
  // An exact size class is created on first use, so this one has no preallocated space.
  req.payload.flags = UpdateFlags::ExactChunkSize;
  req.tag = tag;
  req.retryCount = 1;
  req.debugFlags = tolerateErrors();
  auto retry = send(req);
  engine.set_allow_to_allocate(true);
  ASSERT_OK(retry);
  // Not kNoSpace, which would tell the client that the write was rejected.
  ASSERT_ERROR(retry->result.lengthInfo, RPCCode::kTimeout);
  ASSERT_NE(retry->result.lengthInfo.error().message().find("outcome is unknown"), std::string_view::npos);
  ASSERT_NO_FATAL_FAILURE(expectPending(kHead));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

// The head itself rejects the retry, but its pending version is still committed down the chain.
TEST_F(TestResolvePendingVersion, RetryRejectedByHeadAfterSuccessorCommitted) {
  const auto tag = newTag();
  ASSERT_NO_FATAL_FAILURE(leaveHeadBehind(tag));

  auto &full = StorageServerHelper::components(*storageServers_[kHead]);
  ASSERT_OK(full.checkWorker.stopAndJoin());
  ASSERT_OK(full.allocateWorker.stopAndJoin());
  auto &engine = *full.storageTargets.engines().at(targets_[kHead]->diskIndex());
  engine.set_allow_to_allocate(false);
  WriteReq req;
  req.payload = writeIO(pending_, 0);
  // An exact size class is created on first use, so this one has no preallocated space.
  req.payload.flags = UpdateFlags::ExactChunkSize;
  req.tag = tag;
  req.retryCount = 1;
  req.debugFlags = tolerateErrors();
  auto retry = send(req);
  engine.set_allow_to_allocate(true);
  ASSERT_OK(retry);
  ASSERT_ERROR(retry->result.lengthInfo, RPCCode::kTimeout);
  ASSERT_NE(retry->result.lengthInfo.error().message().find("outcome is unknown"), std::string_view::npos);
  ASSERT_NO_FATAL_FAILURE(expectPending(kHead));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

// The condition of a batch no longer holds when the client retries it, but the batch is still completed later.
TEST_F(TestResolvePendingVersion, RetryAfterReadLockConditionChanged) {
  const ChunkId guarded{0x532, 2};
  auto writeGuarded = [&](const Bytes &data, ETag etag) {
    WriteReq req;
    req.payload = writeIO(data, 0);
    req.payload.key.chunkId = guarded;
    req.payload.desiredTag = std::move(etag);
    req.tag = newTag();
    auto rsp = send(req);
    ASSERT_OK(rsp);
    ASSERT_OK(rsp->result.lengthInfo);
  };
  ASSERT_NO_FATAL_FAILURE(writeBase());
  ASSERT_NO_FATAL_FAILURE(writeGuarded(base_, "old-tag"));

  WriteReq batch;
  batch.payload = writeIO(pending_, 0);
  UpdateIO readLock;
  readLock.key = {{firstChainId_, kInitChainVer()}, guarded};
  readLock.updateType = UpdateType::READ_LOCK;
  readLock.expectedTag = "old-tag";
  batch.payload.next = std::make_unique<UpdateIO>(std::move(readLock));
  batch.tag = newTag();
  batch.debugFlags = tolerateErrors();
  setForwardingBudget(kHead, kGiveUpSoon);
  {
    folly::coro::Baton baton;
    auto guard = lockChannel(kMiddle, baton, batch.tag);
    ASSERT_TRUE(guard->locked());
    auto rsp = send(batch);
    ASSERT_OK(rsp);
    ASSERT_TRUE(rsp->result.lengthInfo.hasError());
  }
  setForwardingBudget(kHead, kPatient);
  ASSERT_NO_FATAL_FAILURE(expectPending(kHead));
  ASSERT_NO_FATAL_FAILURE(writeGuarded(next_, "new-tag"));

  batch.retryCount = 1;
  auto retry = send(batch);
  ASSERT_OK(retry);
  ASSERT_ERROR(retry->result.lengthInfo, RPCCode::kTimeout);
  ASSERT_NE(retry->result.lengthInfo.error().message().find("outcome is unknown"), std::string_view::npos);
  ASSERT_NO_FATAL_FAILURE(expectPending(kHead));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

// An attempt of the same write fails with an unknown outcome before another one finds no space.
TEST_F(TestResolvePendingVersion, NoSpaceAfterUnknownOutcomeKeepsPendingVersion) {
  ASSERT_NO_FATAL_FAILURE(writeBase());
  auto &full = StorageServerHelper::components(*storageServers_[kMiddle]);
  ASSERT_OK(full.checkWorker.stopAndJoin());
  ASSERT_OK(full.allocateWorker.stopAndJoin());
  auto &engine = *full.storageTargets.engines().at(targets_[kMiddle]->diskIndex());
  engine.set_allow_to_allocate(false);

  WriteReq req;
  req.payload = writeIO(pending_, 0);
  // An exact size class is created on first use, so this one has no preallocated space.
  req.payload.flags = UpdateFlags::ExactChunkSize;
  req.tag = newTag();
  req.debugFlags = tolerateErrors();
  setForwardingBudget(kHead, kPatient);
  Result<WriteRsp> rsp = makeError(StatusCode::kUnknown);
  {
    folly::coro::Baton baton;
    auto guard = lockChannel(kMiddle, baton, req.tag);
    ASSERT_TRUE(guard->locked());
    std::thread writer([&] { rsp = send(req); });
    waitUntil([&] { return !targets_[kHead]->uncommitted()->empty(); });
    // At least one attempt meets the locked channel.
    std::this_thread::sleep_for(std::chrono::seconds(1));
    guard.reset();
    writer.join();
  }
  engine.set_allow_to_allocate(true);
  ASSERT_OK(rsp);
  ASSERT_ERROR(rsp->result.lengthInfo, RPCCode::kTimeout);
  ASSERT_NE(rsp->result.lengthInfo.error().message().find("outcome is unknown"), std::string_view::npos);
  ASSERT_NO_FATAL_FAILURE(expectPending(kHead));

  auto next = write(next_, newTag());
  ASSERT_OK(next);
  ASSERT_OK(next->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

TEST_F(TestResolvePendingVersion, BatchOverTwoPendingRequests) {
  const std::vector<ChunkId> chunkIds{chunkId_, ChunkId{0x532, 2}};
  ASSERT_NO_FATAL_FAILURE(failBatchBeforeSuccessor({chunkIds[0]}, newTag()));
  ASSERT_NO_FATAL_FAILURE(failBatchBeforeSuccessor({chunkIds[1]}, newTag(), 2 /*expectedUncommitted*/));

  WriteReq req;
  req.payload = writeIO(next_, 0);
  auto second = writeIO(next_, 0);
  second.key.chunkId = chunkIds[1];
  req.payload.next = std::make_unique<UpdateIO>(std::move(second));
  req.tag = newTag();
  req.debugFlags = tolerateErrors();
  auto rsp = send(req);
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  for (const auto &target : targets_) {
    ASSERT_RESULT_EQ(std::vector<ChunkId>{}, target->uncommitted());
    for (const auto &chunkId : chunkIds) {
      auto metadata = target->queryChunk(chunkId);
      ASSERT_OK(metadata);
      EXPECT_EQ(metadata->commitVer, ChunkVer{2});
      EXPECT_TRUE(metadata->checksum() == checksumOf(next_));
    }
  }
}

// The buffers of a batch are packed. It would not fit into the pool with a buffer of its own for every chunk.
TEST_F(TestResolvePendingVersion, OverwriteOneChunkOfLargePendingBatch) {
  std::vector<ChunkId> chunkIds;
  for (size_t i = 0; i < 100; ++i) {
    chunkIds.emplace_back(0x532, 1 + i);
  }
  ASSERT_NO_FATAL_FAILURE(failBatchBeforeSuccessor(chunkIds, newTag()));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{2}, next_));
}

TEST_F(TestResolvePendingVersion, ConcurrentWritersOfPendingBatch) {
  const std::vector<ChunkId> chunkIds{chunkId_, ChunkId{0x532, 2}};
  ASSERT_NO_FATAL_FAILURE(failBatchBeforeSuccessor(chunkIds, newTag()));

  constexpr size_t kNumWriters = 8;
  std::vector<Result<WriteRsp>> results(kNumWriters, makeError(StatusCode::kUnknown));
  std::vector<std::thread> writers;
  for (size_t i = 0; i < kNumWriters; ++i) {
    writers.emplace_back([&, i] {
      WriteReq req;
      req.payload = writeIO(Bytes(kChunkSize, 0x40 + i), 0);
      req.payload.key.chunkId = chunkIds[i % chunkIds.size()];
      req.tag = newTag();
      req.debugFlags = tolerateErrors();
      results[i] = send(req);
    });
  }
  for (auto &writer : writers) {
    writer.join();
  }
  for (auto &result : results) {
    ASSERT_OK(result);
    ASSERT_OK(result->result.lengthInfo);
  }
  for (const auto &chunkId : chunkIds) {
    auto head = targets_[kHead]->queryChunk(chunkId);
    ASSERT_OK(head);
    EXPECT_EQ(head->commitVer, ChunkVer{1 + kNumWriters / 2});
    for (const auto &target : targets_) {
      auto metadata = target->queryChunk(chunkId);
      ASSERT_OK(metadata);
      EXPECT_EQ(metadata->commitVer, head->commitVer);
      EXPECT_TRUE(metadata->checksum() == head->checksum());
      ASSERT_RESULT_EQ(std::vector<ChunkId>{}, target->uncommitted());
    }
  }
}

// The operations of one RPC are independent. Resolving one leaves the other to its own retry.
TEST_F(TestResolvePendingVersion, OverwriteOneOfTwoPendingTruncates) {
  const ChunkId other{0x532, 2};
  ASSERT_NO_FATAL_FAILURE(writeBase());

  TruncateChunksReq req;
  for (const auto &chunkId : {chunkId_, other}) {
    TruncateChunkOp op;
    op.vChainId = {firstChainId_, kInitChainVer()};
    op.chunkId = chunkId;
    op.chunkLen = kChunkSize / 2;
    op.chunkSize = kChunkSize;
    op.tag = newTag();
    req.payloads.push_back(op);
  }
  req.debugFlags = tolerateErrors();
  net::UserRequestOptions options;
  options.timeout = 60_s;
  setForwardingBudget(kHead, kGiveUpSoon);
  {
    folly::coro::Baton batons[2];
    auto first = lockChannel(kMiddle, batons[0], req.payloads[0].tag);
    auto second = lockChannel(kMiddle, batons[1], req.payloads[1].tag);
    auto rsp = folly::coro::blockingWait(messenger_->truncateChunks(address(kHead), req, &options));
    ASSERT_OK(rsp);
    ASSERT_EQ(rsp->results.size(), 2);
    ASSERT_TRUE(rsp->results[0].lengthInfo.hasError());
    ASSERT_TRUE(rsp->results[1].lengthInfo.hasError());
  }
  setForwardingBudget(kHead, kPatient);

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectCommitted(kHead, ChunkVer{3}, next_));
  ASSERT_RESULT_EQ(std::vector<ChunkId>{other}, targets_[kHead]->uncommitted());

  // The first truncate was completed before the overwrite and must not be applied again.
  for (auto &op : req.payloads) {
    ++op.retryCount;
  }
  auto retry = folly::coro::blockingWait(messenger_->truncateChunks(address(kHead), req, &options));
  ASSERT_OK(retry);
  ASSERT_EQ(retry->results.size(), 2);
  ASSERT_OK(retry->results[0].lengthInfo);
  EXPECT_EQ(retry->results[0].commitVer, ChunkVer{2});
  ASSERT_OK(retry->results[1].lengthInfo);
  EXPECT_EQ(retry->results[1].commitVer, ChunkVer{1});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

TEST_F(TestResolvePendingVersion, OverwriteAfterLosingAllSuccessors) {
  ASSERT_NO_FATAL_FAILURE(failBeforeSuccessor(newTag()));
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(updateRoutingInfo([&](auto &routingInfo) { setTargetOffline(routingInfo, 1); }));
  }

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectCommitted(kHead, ChunkVer{3}, next_));
}

// The middle replica becomes the head of a chain of two, with a version pending that the tail has committed.
TEST_F(TestResolvePendingVersion, OverwriteAfterHeadFailover) {
  ASSERT_NO_FATAL_FAILURE(commitOnlyTail(newTag()));
  ASSERT_TRUE(updateRoutingInfo([&](auto &routingInfo) { setTargetOffline(routingInfo, 0); }));

  WriteReq req;
  req.payload = writeIO(next_, 0);
  req.tag = newTag();
  req.debugFlags = tolerateErrors();
  auto rsp = send(req, kMiddle);
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  for (auto replica : {kMiddle, kTail}) {
    ASSERT_NO_FATAL_FAILURE(expectCommitted(replica, ChunkVer{3}, next_));
    ASSERT_RESULT_EQ(std::vector<ChunkId>{}, targets_[replica]->uncommitted());
  }
}

class TestResolvePendingVersionRdma : public TestResolvePendingVersion {
 protected:
  void SetUp() override {
    if (!hasRdmaDevice()) {
      GTEST_SKIP() << "needs an RDMA device";
    }
    networkType_ = net::Address::RDMA;
    TestResolvePendingVersion::SetUp();
  }
};

// The successor reads the pending chunk over RDMA instead of receiving it inline.
TEST_F(TestResolvePendingVersionRdma, OverwriteAfterSuccessorCommitted) {
  ASSERT_NO_FATAL_FAILURE(leaveHeadBehind(newTag()));

  auto rsp = write(next_, newTag());
  ASSERT_OK(rsp);
  ASSERT_OK(rsp->result.lengthInfo);
  EXPECT_EQ(rsp->result.commitVer, ChunkVer{3});
  ASSERT_NO_FATAL_FAILURE(expectConverged(ChunkVer{3}, next_));
}

}  // namespace
}  // namespace hf3fs::storage
