#include <chrono>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "client/storage/StorageMessenger.h"
#include "tests/GtestHelpers.h"
#include "tests/common/net/ib/SetupIB.h"
#include "tests/lib/Helper.h"
#include "tests/lib/UnitTestFabric.h"

namespace hf3fs::storage {
namespace {

using namespace hf3fs::test;

class TestUpdateReadLock : public UnitTestFabric, public ::testing::TestWithParam<uint32_t> {
 protected:
  TestUpdateReadLock()
      : UnitTestFabric(SystemSetupConfig{4_KB, 1, GetParam(), GetParam(), {folly::fs::temp_directory_path()}}) {}

  void SetUp() override {
    net::test::SetupIB::SetUpTestSuite();
    ASSERT_TRUE(setUpStorageSystem());
    for (size_t i = 0; i < storageServers_.size(); ++i) {
      serverConfigs_[i].verify_worker().set_enable_verify(false);
      ASSERT_OK(StorageServerHelper::components(*storageServers_[i]).verifyWorker.stopAndJoin());
      auto target = TargetMapHelper::targetMap(*storageServers_[i]).getByChainId({firstChainId_, kInitChainVer()});
      ASSERT_OK(target);
      targets_.push_back((*target)->storageTarget);
    }
    // Match UnitTestFabric's client budget: the first write may need connection
    // setup and forwarding retries while other CI tests are using the same disks.
    // The messenger copies the client options when it is constructed, so it must
    // be created only after the timeout is configured.
    messengerConfig_.set_default_timeout(5_s);
    messenger_ = std::make_unique<client::StorageMessenger>(messengerConfig_);
    ASSERT_OK(messenger_->start("TestUpdateReadLock"));
  }

  void TearDown() override {
    if (messenger_) {
      messenger_->stopAndJoin();
    }
    targets_.clear();
    tearDownStorageSystem();
  }

  net::Address serverAddr(size_t index = 0) const {
    return storageServers_[index]->groups().front()->addressList().front();
  }

  UpdateIO readLock(ChunkId chunkId, ETag expectedTag = {}, std::vector<uint8_t> expectedData = {}) {
    UpdateIO io;
    io.key = {{firstChainId_, kInitChainVer()}, chunkId};
    io.updateType = UpdateType::READ_LOCK;
    io.expectedTag = std::move(expectedTag);
    io.inlinebuf.data = std::move(expectedData);
    return io;
  }

  UpdateIO write(ChunkId chunkId, uint8_t value, ETag desiredTag) {
    UpdateIO io;
    io.key = {{firstChainId_, kInitChainVer()}, chunkId};
    io.updateType = UpdateType::WRITE;
    io.length = 64;
    io.chunkSize = setupConfig_.chunk_size();
    io.checksum = ChecksumInfo{ChecksumType::NONE, 0};
    io.inlinebuf.data.assign(io.length, value);
    io.flags = UpdateFlags::InlineChunk;
    io.desiredTag = std::move(desiredTag);
    return io;
  }

  CoTryTask<IOResult> send(UpdateIO io) {
    WriteReq req;
    req.payload = std::move(io);
    req.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
    req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
    auto result = co_await messenger_->write(serverAddr(), req);
    CO_RETURN_ON_ERROR(result);
    co_return std::move(result->result);
  }

  void expectSuccess(const Result<IOResult> &result, std::initializer_list<uint32_t> lengths) {
    ASSERT_OK(result);
    auto *item = &*result;
    for (auto length : lengths) {
      ASSERT_NE(item, nullptr);
      ASSERT_OK(item->lengthInfo);
      EXPECT_EQ(*item->lengthInfo, length);
      item = item->next.get();
    }
    ASSERT_EQ(item, nullptr);
  }

  void expectRejected(const Result<IOResult> &result, status_code_t code, size_t count) {
    ASSERT_OK(result);
    auto *item = &*result;
    for (size_t i = 0; i < count; ++i) {
      ASSERT_NE(item, nullptr);
      ASSERT_ERROR(item->lengthInfo, code);
      item = item->next.get();
    }
    ASSERT_EQ(item, nullptr);
  }

  void expectReadLockResult(const IOResult &result) {
    ASSERT_OK(result.lengthInfo);
    EXPECT_EQ(result.updateVer, ChunkVer{});
    EXPECT_EQ(result.commitVer, ChunkVer{});
    EXPECT_TRUE(result.allocatedBuf.data.empty());
  }

  void expectInvalidReadLockError(const Status &error, std::initializer_list<std::string_view> fields) {
    EXPECT_EQ(error.code(), StatusCode::kInvalidArg);
    EXPECT_NE(error.message().find("READ_LOCK"), std::string_view::npos) << error.describe();
    for (auto field : fields) {
      EXPECT_NE(error.message().find(field), std::string_view::npos) << field << ": " << error.describe();
    }
  }

  void expectContents(ChunkId chunkId, uint8_t value) { expectContents(chunkId, std::vector<uint8_t>(64, value)); }

  void expectContents(ChunkId chunkId, const std::vector<uint8_t> &expected) {
    for (size_t i = 0; i < storageServers_.size(); ++i) {
      SCOPED_TRACE(i);
      BatchReadReq req;
      req.payloads.emplace_back();
      req.payloads.back().key = {{firstChainId_, kInitChainVer()}, chunkId};
      req.payloads.back().length = expected.size();
      auto result = folly::coro::blockingWait(messenger_->batchRead(serverAddr(i), req));
      ASSERT_OK(result);
      ASSERT_EQ(result->results.size(), 1);
      ASSERT_OK(result->results.front().lengthInfo);
      EXPECT_EQ(*result->results.front().lengthInfo, expected.size());
      EXPECT_EQ(result->results.front().allocatedBuf.data, expected);
    }
  }

  net::Client::Config messengerConfig_;
  // Created in SetUp, after the client budget is configured: the messenger's
  // client snapshots its request options at construction (see Client.h).
  std::unique_ptr<client::StorageMessenger> messenger_;
  std::vector<std::shared_ptr<StorageTarget>> targets_;
};

TEST_P(TestUpdateReadLock, OptionalTagAllowsMissingChunksWithoutCreatingThem) {
  const ChunkId first(1, 1);
  const ChunkId second(1, 2);
  auto io = readLock(first);
  io.next = std::make_unique<UpdateIO>(readLock(second));
  auto result = folly::coro::blockingWait(send(std::move(io)));
  expectSuccess(result, {0, 0});
  ASSERT_OK(result);
  expectReadLockResult(*result);
  ASSERT_NE(result->next, nullptr);
  expectReadLockResult(*result->next);
  for (const auto &target : targets_) {
    ASSERT_ERROR(target->queryChunk(first), StorageCode::kChunkMetadataNotFound);
    ASSERT_ERROR(target->queryChunk(second), StorageCode::kChunkMetadataNotFound);
  }
}

TEST_P(TestUpdateReadLock, MatchingAndAbsentTagsPreserveChunkMetadata) {
  const ChunkId chunkId(2, 1);
  expectSuccess(folly::coro::blockingWait(send(write(chunkId, 0x37, "original-tag"))), {64});
  std::vector<ChunkMetadata> before;
  for (const auto &target : targets_) {
    auto metadata = target->queryChunk(chunkId);
    ASSERT_OK(metadata);
    before.push_back(*metadata);
  }

  for (const ETag &tag : {ETag{}, ETag{"original-tag"}}) {
    auto io = readLock(chunkId, tag);
    io.flags = UpdateFlags::FromBlobClient;
    io.tag = UpdateIOTag{RequestId{2}, {ChannelId{2}, ChannelSeqNum{1}}};
    auto result = folly::coro::blockingWait(send(std::move(io)));
    expectSuccess(result, {0});
    ASSERT_OK(result);
    expectReadLockResult(*result);
    for (size_t i = 0; i < targets_.size(); ++i) {
      auto after = targets_[i]->queryChunk(chunkId);
      ASSERT_OK(after);
      EXPECT_EQ(*after, before[i]);
    }
  }
  expectContents(chunkId, 0x37);
}

TEST_P(TestUpdateReadLock, MatchingInlineDataPreservesChunkMetadata) {
  const ChunkId chunkId(15, 1);
  const std::vector<uint8_t> data{0, 0x80, 0xff, 0, 0x42, 0x7f, 0xfe};
  auto initial = write(chunkId, 0, "guard-tag");
  initial.length = data.size();
  initial.inlinebuf.data = data;
  ASSERT_NO_FATAL_FAILURE(
      expectSuccess(folly::coro::blockingWait(send(std::move(initial))), {static_cast<uint32_t>(data.size())}));
  std::vector<ChunkMetadata> before;
  for (const auto &target : targets_) {
    auto metadata = target->queryChunk(chunkId);
    ASSERT_OK(metadata);
    ASSERT_FALSE(metadata->inlineData.empty());
    before.push_back(*metadata);
  }

  for (const ETag &tag : {ETag{}, ETag{"guard-tag"}}) {
    auto io = readLock(chunkId, tag, data);
    io.flags = UpdateFlags::FromBlobClient;
    auto result = folly::coro::blockingWait(send(std::move(io)));
    expectSuccess(result, {0});
    ASSERT_OK(result);
    expectReadLockResult(*result);
    for (size_t i = 0; i < targets_.size(); ++i) {
      auto metadata = targets_[i]->queryChunk(chunkId);
      ASSERT_OK(metadata);
      EXPECT_EQ(*metadata, before[i]);
    }
  }
  expectContents(chunkId, data);
}

TEST_P(TestUpdateReadLock, InlineDataConditionsRejectWholeBatchBeforeAnyWrites) {
  const ChunkId overwritten(16, 1);
  const ChunkId created(16, 2);
  const ChunkId inlineGuard(16, 3);
  const ChunkId diskGuard(16, 4);
  const ChunkId missing(16, 5);
  std::vector<uint8_t> data(64, 0x83);
  data.front() = 0;
  data.back() = 0xff;
  expectSuccess(folly::coro::blockingWait(send(write(overwritten, 0x28, "unchanged"))), {64});
  for (const auto &chunkId : {inlineGuard, diskGuard}) {
    auto io = write(chunkId, 0, "guard-tag");
    io.inlinebuf.data = data;
    if (chunkId == diskGuard) {
      io.flags = UpdateFlags{};
    }
    expectSuccess(folly::coro::blockingWait(send(std::move(io))), {64});
  }
  expectSuccess(folly::coro::blockingWait(send(readLock(diskGuard, "guard-tag"))), {0});

  std::map<ChunkId, std::vector<ChunkMetadata>> before;
  for (const auto &chunkId : {overwritten, inlineGuard, diskGuard}) {
    for (const auto &target : targets_) {
      auto metadata = target->queryChunk(chunkId);
      ASSERT_OK(metadata);
      ASSERT_EQ(metadata->inlineData.empty(), chunkId == diskGuard);
      before[chunkId].push_back(*metadata);
    }
  }

  auto different = data;
  different.back() ^= 0xff;
  auto shorter = data;
  shorter.pop_back();
  auto longer = data;
  longer.push_back(0);
  struct Condition {
    const char *name;
    ChunkId chunkId;
    ETag tag;
    std::vector<uint8_t> expectedData;
    status_code_t error;
  };
  const std::vector<Condition> conditions{
      {"different byte", inlineGuard, {}, different, StorageCode::kChunkDataMismatch},
      {"matching prefix only", inlineGuard, {}, shorter, StorageCode::kChunkDataMismatch},
      {"longer data", inlineGuard, {}, longer, StorageCode::kChunkDataMismatch},
      {"missing chunk", missing, {}, data, StorageCode::kChunkMetadataNotFound},
      {"disk chunk with matching data", diskGuard, {}, data, StatusCode::kInvalidArg},
      {"matching tag with different data", inlineGuard, "guard-tag", different, StorageCode::kChunkDataMismatch},
      {"different tag with matching data", inlineGuard, "wrong-tag", data, StorageCode::kChunkETagMismatch},
  };
  for (const auto &condition : conditions) {
    SCOPED_TRACE(condition.name);
    auto io = write(overwritten, 0x39, "replacement");
    io.next = std::make_unique<UpdateIO>(write(created, 0x4a, "new-chunk"));
    io.next->next = std::make_unique<UpdateIO>(readLock(condition.chunkId, condition.tag, condition.expectedData));
    auto result = folly::coro::blockingWait(send(std::move(io)));
    expectRejected(result, condition.error, 3);
    ASSERT_OK(result);
    if (condition.error == StatusCode::kInvalidArg) {
      for (auto *item = &*result; item != nullptr; item = item->next.get()) {
        ASSERT_ERROR(item->lengthInfo, StatusCode::kInvalidArg);
        expectInvalidReadLockError(item->lengthInfo.error(), {"inlinebuf", "requires an inline chunk"});
      }
    }
    for (size_t i = 0; i < targets_.size(); ++i) {
      ASSERT_ERROR(targets_[i]->queryChunk(created), StorageCode::kChunkMetadataNotFound);
      ASSERT_ERROR(targets_[i]->queryChunk(missing), StorageCode::kChunkMetadataNotFound);
      for (const auto &[chunkId, snapshots] : before) {
        auto metadata = targets_[i]->queryChunk(chunkId);
        ASSERT_OK(metadata);
        EXPECT_EQ(*metadata, snapshots[i]);
      }
    }
  }
  expectContents(overwritten, 0x28);
  expectContents(inlineGuard, data);
  expectContents(diskGuard, data);
}

TEST_P(TestUpdateReadLock, MismatchedTagRejectsAllWritesEvenWhenGuardComesLast) {
  const ChunkId overwritten(3, 1);
  const ChunkId created(3, 2);
  const ChunkId guarded(3, 3);
  expectSuccess(folly::coro::blockingWait(send(write(overwritten, 0x21, "unchanged"))), {64});
  expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x42, "guard-tag"))), {64});
  std::vector<ChunkMetadata> before;
  for (const auto &target : targets_) {
    auto metadata = target->queryChunk(overwritten);
    ASSERT_OK(metadata);
    before.push_back(*metadata);
  }

  auto io = write(overwritten, 0x83, "replacement");
  io.next = std::make_unique<UpdateIO>(write(created, 0x94, "new-chunk"));
  io.next->next = std::make_unique<UpdateIO>(readLock(guarded, "wrong-tag"));
  auto result = folly::coro::blockingWait(send(std::move(io)));
  expectRejected(result, StorageCode::kChunkETagMismatch, 3);
  for (size_t i = 0; i < targets_.size(); ++i) {
    auto after = targets_[i]->queryChunk(overwritten);
    ASSERT_OK(after);
    EXPECT_EQ(*after, before[i]);
    ASSERT_ERROR(targets_[i]->queryChunk(created), StorageCode::kChunkMetadataNotFound);
  }
  expectContents(overwritten, 0x21);
  expectContents(guarded, 0x42);
}

TEST_P(TestUpdateReadLock, TaggedMissingChunkRejectsWholeRequest) {
  const ChunkId created(4, 1);
  const ChunkId missing(4, 2);
  auto io = write(created, 0x51, "new-chunk");
  io.next = std::make_unique<UpdateIO>(readLock(missing, "required-tag"));
  auto result = folly::coro::blockingWait(send(std::move(io)));
  expectRejected(result, StorageCode::kChunkMetadataNotFound, 2);
  for (const auto &target : targets_) {
    ASSERT_ERROR(target->queryChunk(created), StorageCode::kChunkMetadataNotFound);
    ASSERT_ERROR(target->queryChunk(missing), StorageCode::kChunkMetadataNotFound);
  }
}

TEST_P(TestUpdateReadLock, MixedBatchPreservesReadResultsAndReplicatesWrites) {
  const ChunkId firstGuard(5, 1);
  const ChunkId created(5, 2);
  const ChunkId secondGuard(5, 3);
  expectSuccess(folly::coro::blockingWait(send(write(firstGuard, 0x11, "first-tag"))), {64});
  expectSuccess(folly::coro::blockingWait(send(write(secondGuard, 0x22, "second-tag"))), {64});

  auto io = readLock(firstGuard, "first-tag", std::vector<uint8_t>(64, 0x11));
  io.next = std::make_unique<UpdateIO>(write(created, 0x33, "written-tag"));
  io.next->next = std::make_unique<UpdateIO>(readLock(secondGuard, "second-tag", std::vector<uint8_t>(64, 0x22)));
  auto result = folly::coro::blockingWait(send(std::move(io)));
  expectSuccess(result, {0, 64, 0});
  ASSERT_OK(result);
  expectReadLockResult(*result);
  ASSERT_NE(result->next, nullptr);
  ASSERT_NE(result->next->next, nullptr);
  expectReadLockResult(*result->next->next);
  for (const auto &target : targets_) {
    auto metadata = target->queryChunk(created);
    ASSERT_OK(metadata);
    EXPECT_EQ(metadata->etag, "written-tag");
  }
  expectContents(created, 0x33);
  expectContents(firstGuard, 0x11);
  expectContents(secondGuard, 0x22);
}

TEST_P(TestUpdateReadLock, TailTimestampRejectionDiscardsPendingBatchWrites) {
  // The rejection has to come from the first attempt. After a timeout the outcome is unknown and the write is kept.
  for (auto &config : serverConfigs_) {
    config.reliable_forwarding().set_retry_first_wait(10_s);
  }
  const ChunkId overwritten(17, 1);
  const ChunkId created(17, 2);
  const ChunkId guard(17, 3);
  const AccessTimestamp originalTimestamp{1};
  auto initial = write(overwritten, 0x21, "original");
  initial.accessTimestamp = originalTimestamp;
  ASSERT_NO_FATAL_FAILURE(expectSuccess(folly::coro::blockingWait(send(std::move(initial))), {64}));

  // Only the tail advances its timestamp. Each predecessor can persist the whole batch before forwarding.
  BatchReadReq read;
  auto &payload = read.payloads.emplace_back();
  payload.key = {{firstChainId_, kInitChainVer()}, overwritten};
  payload.length = 64;
  payload.flags = ReadFlags::UPDATE_ACCESS_TS_PRIMARY;
  auto response = folly::coro::blockingWait(messenger_->batchRead(serverAddr(targets_.size() - 1), read));
  ASSERT_OK(response);
  ASSERT_EQ(response->results.size(), 1);
  ASSERT_OK(response->results.front().lengthInfo);
  for (size_t i = 0; i < targets_.size(); ++i) {
    auto meta = targets_[i]->queryChunk(overwritten);
    ASSERT_OK(meta);
    ASSERT_EQ(meta->accessTimestamp == originalTimestamp, i + 1 < targets_.size());
  }

  auto io = readLock(guard);
  io.next = std::make_unique<UpdateIO>(write(created, 0x32, "created"));
  io.next->next = std::make_unique<UpdateIO>(write(overwritten, 0x43, "replacement"));
  io.next->next->maxAccessTimestamp = originalTimestamp.raw();
  auto result = folly::coro::blockingWait(send(io));
  ASSERT_OK(result);
  ASSERT_NE(result->next, nullptr);
  ASSERT_NE(result->next->next, nullptr);
  ASSERT_ERROR(result->next->next->lengthInfo, StorageCode::kChunkAccessTimestampMismatch);
  for (const auto &target : targets_) {
    ASSERT_RESULT_EQ(std::vector<ChunkId>{}, target->uncommitted());
    ASSERT_ERROR(target->queryChunk(created), StorageCode::kChunkMetadataNotFound);
  }
  ASSERT_NO_FATAL_FAILURE(expectContents(overwritten, 0x21));

  io.next->next->maxAccessTimestamp = 0;
  ASSERT_NO_FATAL_FAILURE(expectSuccess(folly::coro::blockingWait(send(std::move(io))), {0, 64, 64}));
  expectContents(overwritten, 0x43);
  expectContents(created, 0x32);
}

TEST_P(TestUpdateReadLock, NoSpaceDiscardsPendingWriteOnCurrentRoute) {
  // The rejection has to come from the first attempt. After a timeout the outcome is unknown and the write is kept.
  for (auto &config : serverConfigs_) {
    config.reliable_forwarding().set_retry_first_wait(10_s);
  }
  const ChunkId chunk(18, 1);
  auto &full = StorageServerHelper::components(*storageServers_.back());
  ASSERT_OK(full.checkWorker.stopAndJoin());
  ASSERT_OK(full.allocateWorker.stopAndJoin());
  auto &engine = *full.storageTargets.engines().at(targets_.back()->diskIndex());
  engine.set_allow_to_allocate(false);

  auto &head = TargetMapHelper::targetMap(*storageServers_.front());
  VersionedChainId version{firstChainId_, kInitChainVer()};
  if (GetParam() == 3) {
    // A still forwards to B at v1. B replies with v2 (A -> C -> B), so A retries on the full replica C.
    auto original = head.getByChainId(version);
    ASSERT_OK(original);
    ASSERT_TRUE((*original)->chainRouting);
    auto route = *(*original)->chainRouting;
    ++route.vChainId.chainVer;
    std::swap(route.targets.at(1), route.targets.at(2));
    for (size_t i = 1; i < targets_.size(); ++i) {
      ASSERT_OK(TargetMapHelper::targetMap(*storageServers_[i]).updateChainRouting(route));
    }
    version = route.vChainId;
  }

  // The full replica has no preallocated groups in this fresh exact-size class.
  auto io = write(chunk, 0x36, "created");
  io.flags = UpdateFlags::ExactChunkSize;
  io.next = std::make_unique<UpdateIO>(readLock(ChunkId{18, 2}));
  auto result = folly::coro::blockingWait(send(io));
  ASSERT_OK(result);
  ASSERT_ERROR(result->lengthInfo, StorageClientCode::kNoSpace);
  if (GetParam() == 3) {
    auto rerouted = head.getByChainId(version);
    ASSERT_OK(rerouted);
    ASSERT_TRUE((*rerouted)->successor);
    EXPECT_EQ((*rerouted)->successor->targetInfo.targetId, targets_.back()->targetId());
  }
  for (const auto &target : targets_) {
    ASSERT_RESULT_EQ(std::vector<ChunkId>{}, target->uncommitted());
    ASSERT_ERROR(target->queryChunk(chunk), StorageCode::kChunkMetadataNotFound);
  }
  engine.set_allow_to_allocate(true);
  LIST_FOREACH(payload, io) { payload->key.vChainId = version; }
  ASSERT_NO_FATAL_FAILURE(expectSuccess(folly::coro::blockingWait(send(std::move(io))), {64, 0}));
  for (const auto &target : targets_) {
    auto meta = target->queryChunk(chunk);
    ASSERT_OK(meta);
    EXPECT_EQ(meta->chainVer, version.chainVer);
    EXPECT_EQ(meta->etag, "created");
  }
}

TEST_P(TestUpdateReadLock, InterruptedForwardingRetainsPendingWrite) {
  const ChunkId chunk(19, 1);
  StorageServerHelper::components(*storageServers_.front()).reliableForwarding.beforeStop();
  auto io = write(chunk, 0x47, "pending");
  io.next = std::make_unique<UpdateIO>(readLock(ChunkId{19, 2}));
  auto result = folly::coro::blockingWait(send(std::move(io)));
  ASSERT_NO_FATAL_FAILURE(expectRejected(result, RPCCode::kRequestRefused, 2));
  ASSERT_RESULT_EQ(std::vector<ChunkId>{chunk}, targets_.front()->uncommitted());
  ASSERT_ERROR(targets_.front()->queryChunk(chunk), StorageCode::kChunkMetadataNotFound);
}

TEST_P(TestUpdateReadLock, ForwardedBatchReplayPreservesReadResults) {
  const ChunkId guarded(6, 1);
  const ChunkId created(6, 2);
  expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x46, "guard-tag"))), {64});

  UpdateReq req;
  req.payload = readLock(guarded, "guard-tag", std::vector<uint8_t>(64, 0x46));
  req.payload.next = std::make_unique<UpdateIO>(write(created, 0x57, "written-tag"));
  req.payload.next->updateVer = ChunkVer{1};
  req.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
  req.options.skipDeduplication = true;
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
  auto first = folly::coro::blockingWait(messenger_->update(serverAddr(), req));
  ASSERT_OK(first);
  ASSERT_OK(first->result.lengthInfo);
  expectReadLockResult(first->result);
  ASSERT_NE(first->result.next, nullptr);
  ASSERT_OK(first->result.next->lengthInfo);

  auto replay = folly::coro::blockingWait(messenger_->update(serverAddr(), req));
  ASSERT_OK(replay);
  ASSERT_OK(replay->result.lengthInfo);
  expectReadLockResult(replay->result);
  EXPECT_EQ(replay->result.commitChainVer, first->result.commitChainVer);
  EXPECT_NE(replay->result.commitChainVer, ChainVer{});
  ASSERT_NE(replay->result.next, nullptr);
  ASSERT_OK(replay->result.next->lengthInfo);
  EXPECT_EQ(*replay->result.next->lengthInfo, 64);
  EXPECT_EQ(replay->result.next->commitVer, first->result.next->commitVer);
  EXPECT_EQ(replay->result.next->next, nullptr);
  expectContents(created, 0x57);
}

TEST_P(TestUpdateReadLock, ForwardedMismatchReturnsAnRpcErrorBeforeWriting) {
  const ChunkId guarded(7, 1);
  const ChunkId created(7, 2);
  expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x61, "guard-tag"))), {64});

  for (bool compareData : {false, true}) {
    SCOPED_TRACE(compareData);
    UpdateReq req;
    req.payload = write(created, 0x72, "written-tag");
    req.payload.updateVer = ChunkVer{1};
    req.payload.next = std::make_unique<UpdateIO>(readLock(guarded, compareData ? "guard-tag" : "wrong-tag"));
    if (compareData) {
      req.payload.next->inlinebuf.data.assign(64, 0x62);
    }
    req.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
    req.options.skipDeduplication = true;
    req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
    auto result = folly::coro::blockingWait(messenger_->update(serverAddr(), req));
    ASSERT_ERROR(result, compareData ? StorageCode::kChunkDataMismatch : StorageCode::kChunkETagMismatch);
    for (const auto &target : targets_) {
      ASSERT_ERROR(target->queryChunk(created), StorageCode::kChunkMetadataNotFound);
    }
  }
  expectContents(guarded, 0x61);
}

TEST_P(TestUpdateReadLock, DuplicateWriteReturnsTheEntireCachedMixedResult) {
  const ChunkId guarded(11, 1);
  const ChunkId created(11, 2);
  const ChunkId missing(11, 3);
  expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x41, "guard-tag"))), {64});
  ASSERT_FALSE(serverConfigs_.front().storage().skip_deduplication());

  WriteReq req;
  req.payload = readLock(guarded, "guard-tag", std::vector<uint8_t>(64, 0x41));
  req.payload.next = std::make_unique<UpdateIO>(write(created, 0x52, "written-tag"));
  req.payload.next->next = std::make_unique<UpdateIO>(readLock(missing));
  req.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
  auto first = folly::coro::blockingWait(messenger_->write(serverAddr(), req));
  ASSERT_OK(first);
  expectSuccess(Result<IOResult>{first->result}, {0, 64, 0});

  // A successful retry returns the original result even after the guard changes.
  // Rechecking the ETag or inline data would reject this already committed request.
  expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x63, "changed-tag"))), {64});
  auto replay = folly::coro::blockingWait(messenger_->write(serverAddr(), req));
  ASSERT_OK(replay);
  expectSuccess(Result<IOResult>{replay->result}, {0, 64, 0});
  // IOResult's default equality compares linked-list pointers, so compare the wire values.
  EXPECT_EQ(serde::serialize(replay->result), serde::serialize(first->result));
  for (const auto &target : targets_) {
    ASSERT_ERROR(target->queryChunk(missing), StorageCode::kChunkMetadataNotFound);
  }
  expectContents(created, 0x52);
  expectContents(guarded, 0x63);
}

TEST_P(TestUpdateReadLock, ClientCanSkipDeduplicationAcrossReplicas) {
  // The client releases its channel after a successful write. Save it to replay the same request tag.
  struct ReplayableWrite : client::WriteIO {
    explicit ReplayableWrite(client::WriteIO io)
        : WriteIO(std::move(io)) {}
    void setResult(IOResult result) override {
      channel = routingTarget.channel;
      WriteIO::setResult(std::move(result));
    }
    UpdateChannel channel;
  };

  ASSERT_FALSE(serverConfigs_.front().storage().skip_deduplication());
  const ChunkId id(11, 4);
  auto payload = write(id, 0x51, "tag");
  ReplayableWrite io(storageClient_->createWriteIO(firstChainId_,
                                                   id,
                                                   payload.offset,
                                                   payload.length,
                                                   payload.chunkSize,
                                                   payload.inlinebuf.data.data(),
                                                   nullptr,
                                                   payload.flags,
                                                   payload.expectedTag,
                                                   payload.desiredTag));
  client::WriteOptions options;
  options.set_skipDeduplication(true);
  ASSERT_OK(folly::coro::blockingWait(storageClient_->write(io, {}, options)));
  ASSERT_OK(io.result.lengthInfo);
  ASSERT_EQ(io.result.commitVer, ChunkVer{1});
  ASSERT_NE(io.channel.id, ChannelId{0});

  WriteReq replay;
  replay.payload = std::move(payload);
  replay.tag = MessageTag{clientId_, io.requestId, io.channel};
  auto expectReplayVersion = [&](bool skipDeduplication, ChunkVer expectedVersion) {
    replay.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
    if (skipDeduplication) BITFLAGS_SET(replay.featureFlags, FeatureFlags::SKIP_DEDUPLICATION);
    auto response = folly::coro::blockingWait(messenger_->write(serverAddr(), replay));
    ASSERT_OK(response);
    ASSERT_OK(response->result.lengthInfo);
    EXPECT_EQ(response->result.commitVer, expectedVersion);
    for (const auto &target : targets_) {
      auto meta = target->queryChunk(id);
      ASSERT_OK(meta);
      EXPECT_EQ(meta->commitVer, expectedVersion);
    }
  };
  // The first unflagged replay executes and caches version 2. A second replay hits that cache.
  // Setting the request flag then bypasses the existing cached result on every replica.
  ASSERT_NO_FATAL_FAILURE(expectReplayVersion(false, ChunkVer{2}));
  ASSERT_NO_FATAL_FAILURE(expectReplayVersion(false, ChunkVer{2}));
  ASSERT_NO_FATAL_FAILURE(expectReplayVersion(true, ChunkVer{3}));
}

TEST_P(TestUpdateReadLock, SyncingSuccessorDoesNotReadOrCreateAnAbsentGuard) {
  if (GetParam() == 1) {
    GTEST_SKIP() << "A syncing successor requires multiple replicas";
  }
  for (auto &server : storageServers_) {
    ASSERT_OK(StorageServerHelper::components(*server).resyncWorker.stopAndJoin());
  }
  const ChunkId missing(12, 1);
  const ChunkId created(12, 2);
  const ChunkId guarded(12, 3);
  ASSERT_NO_FATAL_FAILURE(expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x84, "guard-tag"))), {64}));

  // Leave the guard absent only on the future syncing successor.
  UpdateReq remove;
  remove.payload = readLock(guarded);
  remove.payload.updateType = UpdateType::REMOVE;
  remove.payload.updateVer = ChunkVer{2};
  remove.options.skipDeduplication = true;
  remove.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
  auto removed = folly::coro::blockingWait(messenger_->update(serverAddr(storageServers_.size() - 1), remove));
  ASSERT_OK(removed);
  ASSERT_OK(removed->result.lengthInfo);
  ASSERT_ERROR(targets_.back()->queryChunk(guarded), StorageCode::kChunkMetadataNotFound);
  std::vector<ChunkMetadata> before;
  for (size_t i = 0; i + 1 < targets_.size(); ++i) {
    auto metadata = targets_[i]->queryChunk(guarded);
    ASSERT_OK(metadata);
    ASSERT_EQ(metadata->etag, "guard-tag");
    ASSERT_EQ(metadata->inlineData, std::string(64, '\x84'));
    before.push_back(*metadata);
  }

  ASSERT_TRUE(updateRoutingInfo([&](auto &routingInfo) {
    auto &chain = routingInfo.chains[firstChainId_];
    chain.targets.back().publicState = flat::PublicTargetState::SYNCING;
    routingInfo.targets[chain.targets.back().targetId].publicState = flat::PublicTargetState::SYNCING;
  }));
  auto predecessor = TargetMapHelper::targetMap(*storageServers_[storageServers_.size() - 2])
                         .getByChainId({firstChainId_, kInitChainVer()});
  ASSERT_OK(predecessor);
  ASSERT_TRUE((*predecessor)->successor.has_value());
  ASSERT_EQ((*predecessor)->successor->targetInfo.publicState, flat::PublicTargetState::SYNCING);

  auto io = readLock(missing);
  io.next = std::make_unique<UpdateIO>(write(created, 0x73, "written-tag"));
  io.next->next = std::make_unique<UpdateIO>(readLock(guarded, "guard-tag", std::vector<uint8_t>(64, 0x84)));
  auto result = folly::coro::blockingWait(send(std::move(io)));
  expectSuccess(result, {0, 64, 0});
  ASSERT_OK(result);
  expectReadLockResult(*result);
  for (const auto &target : targets_) {
    ASSERT_ERROR(target->queryChunk(missing), StorageCode::kChunkMetadataNotFound);
    auto metadata = target->queryChunk(created);
    ASSERT_OK(metadata);
    EXPECT_EQ(metadata->etag, "written-tag");
    EXPECT_EQ(metadata->size, 64);
  }
  ASSERT_ERROR(targets_.back()->queryChunk(guarded), StorageCode::kChunkMetadataNotFound);
  for (size_t i = 0; i + 1 < targets_.size(); ++i) {
    auto metadata = targets_[i]->queryChunk(guarded);
    ASSERT_OK(metadata);
    EXPECT_EQ(*metadata, before[i]);
  }
}

TEST_P(TestUpdateReadLock, SharedRequestsCoexistAndBlockWrites) {
  const ChunkId chunkId(8, 1);
  expectSuccess(folly::coro::blockingWait(send(write(chunkId, 0x18, "guard-tag"))), {64});
  const std::map<ChunkId, bool> modes{{chunkId, true}};
  auto locks = folly::coro::blockingWait(targets_.front()->lockChunks(modes, "held-reader"));
  auto release = folly::makeGuard([&] { locks.second.clear(); });

  auto reader = send(readLock(chunkId, "guard-tag")).scheduleOn(&requestExe_).start().via(&requestExe_);
  reader.wait(std::chrono::seconds(5));
  if (!reader.isReady()) {
    locks.second.clear();
    reader.wait();
    FAIL() << "A READ_LOCK request must share an existing read lock";
  }
  expectSuccess(std::move(reader).get(), {0});

  auto writer = send(write(chunkId, 0x29, "replacement")).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    locks.second.clear();
    if (writer.valid()) writer.wait();
  });
  writer.wait(std::chrono::milliseconds(100));
  EXPECT_FALSE(writer.isReady());
  locks.second.clear();
  expectSuccess(std::move(writer).get(), {64});
  expectContents(chunkId, 0x29);
}

TEST_P(TestUpdateReadLock, SharedRequestsWaitForAnExclusiveLock) {
  const ChunkId chunkId(9, 1);
  expectSuccess(folly::coro::blockingWait(send(write(chunkId, 0x39, "guard-tag"))), {64});
  const std::map<ChunkId, bool> modes{{chunkId, false}};
  auto locks = folly::coro::blockingWait(targets_.front()->lockChunks(modes, "held-writer"));
  auto reader = send(readLock(chunkId, "guard-tag")).scheduleOn(&requestExe_).start().via(&requestExe_);
  auto finish = folly::makeGuard([&] {
    locks.second.clear();
    if (reader.valid()) reader.wait();
  });
  reader.wait(std::chrono::milliseconds(100));
  EXPECT_FALSE(reader.isReady());
  locks.second.clear();
  expectSuccess(std::move(reader).get(), {0});
}

TEST_P(TestUpdateReadLock, InvalidReadLockAndUnknownUpdateTypeRejectWholeRequest) {
  const ChunkId created(10, 1);
  const ChunkId guarded(10, 2);
  for (bool unknownType : {false, true}) {
    SCOPED_TRACE(unknownType);
    auto io = write(created, 0x71, "written-tag");
    io.next = std::make_unique<UpdateIO>(readLock(guarded));
    if (unknownType) {
      io.next->updateType = static_cast<UpdateType>(255);
    } else {
      io.next->desiredTag = "must-not-mutate";
    }
    auto result = folly::coro::blockingWait(send(std::move(io)));
    expectRejected(result, StatusCode::kInvalidArg, 2);
    for (const auto &target : targets_) {
      ASSERT_ERROR(target->queryChunk(created), StorageCode::kChunkMetadataNotFound);
      ASSERT_ERROR(target->queryChunk(guarded), StorageCode::kChunkMetadataNotFound);
    }
  }
}

TEST_P(TestUpdateReadLock, ReadLockRejectsEachWriteParameterBeforeWriting) {
  const ChunkId created(13, 1);
  const ChunkId guarded(13, 2);
  ASSERT_NO_FATAL_FAILURE(expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x25, "guard-tag"))), {64}));
  std::vector<ChunkMetadata> before;
  for (const auto &target : targets_) {
    auto metadata = target->queryChunk(guarded);
    ASSERT_OK(metadata);
    before.push_back(*metadata);
  }

  struct InvalidParameter {
    const char *name;
    const char *field;
    void (*set)(UpdateIO &);
  };
  const std::vector<InvalidParameter> parameters{
      {"offset", "offset", [](UpdateIO &io) { io.offset = 1; }},
      {"length", "length", [](UpdateIO &io) { io.length = 1; }},
      {"chunkSize", "chunkSize", [](UpdateIO &io) { io.chunkSize = 4_KB; }},
      {"updateVer", "updateVer", [](UpdateIO &io) { io.updateVer = ChunkVer{1}; }},
      {"rdmabuf address", "rdmabuf", [](UpdateIO &io) { io.rdmabuf = net::RDMARemoteBuf(1, 0, {}); }},
      {"rdmabuf length without address", "rdmabuf", [](UpdateIO &io) { io.rdmabuf = net::RDMARemoteBuf(0, 1, {}); }},
      {"rdmabuf rkey without address",
       "rdmabuf",
       [](UpdateIO &io) {
         io.rdmabuf.rkeys()[0].devId = 0;
         io.rdmabuf.rkeys()[0].rkey = 1;
       }},
      {"desiredTag", "desiredTag", [](UpdateIO &io) { io.desiredTag = "must-not-mutate"; }},
      {"checksum type", "checksum", [](UpdateIO &io) { io.checksum.type = ChecksumType::CRC32C; }},
      {"checksum value with NONE type", "checksum", [](UpdateIO &io) { io.checksum.value = 1; }},
      {"maxAccessTimestamp", "maxAccessTimestamp", [](UpdateIO &io) { io.maxAccessTimestamp = 1; }},
      {"accessTimestamp", "accessTimestamp", [](UpdateIO &io) { io.accessTimestamp = AccessTimestamp{1}; }},
      {"FailIfExists", "flags", [](UpdateIO &io) { io.flags = UpdateFlags::FailIfExists; }},
      {"InlineChunk", "flags", [](UpdateIO &io) { io.flags = UpdateFlags::InlineChunk; }},
      {"PutChunk", "flags", [](UpdateIO &io) { io.flags = UpdateFlags::PutChunk; }},
      {"TagMatchOrCreate", "flags", [](UpdateIO &io) { io.flags = UpdateFlags::TagMatchOrCreate; }},
      {"ExactChunkSize", "flags", [](UpdateIO &io) { io.flags = UpdateFlags::ExactChunkSize; }},
      {"unknown flag", "flags", [](UpdateIO &io) { io.flags = static_cast<UpdateFlags>(128); }},
      {"FromBlobClient with a write flag",
       "flags",
       [](UpdateIO &io) { io.flags = UpdateFlags::FromBlobClient | UpdateFlags::PutChunk; }},
  };
  for (const auto &parameter : parameters) {
    SCOPED_TRACE(parameter.name);
    auto io = write(created, 0x47, "written-tag");
    io.next = std::make_unique<UpdateIO>(readLock(guarded, "guard-tag"));
    parameter.set(*io.next);
    auto result = folly::coro::blockingWait(send(std::move(io)));
    expectRejected(result, StatusCode::kInvalidArg, 2);
    ASSERT_OK(result);
    for (auto *item = &*result; item != nullptr; item = item->next.get()) {
      ASSERT_ERROR(item->lengthInfo, StatusCode::kInvalidArg);
      expectInvalidReadLockError(item->lengthInfo.error(), {parameter.field});
    }
    for (size_t i = 0; i < targets_.size(); ++i) {
      ASSERT_ERROR(targets_[i]->queryChunk(created), StorageCode::kChunkMetadataNotFound);
      auto after = targets_[i]->queryChunk(guarded);
      ASSERT_OK(after);
      EXPECT_EQ(*after, before[i]);
    }
  }
  expectContents(guarded, 0x25);
}

TEST_P(TestUpdateReadLock, BothRpcMethodsReportAllInvalidReadLockFieldsBeforeWriting) {
  const ChunkId created(14, 1);
  const ChunkId guarded(14, 2);
  expectSuccess(folly::coro::blockingWait(send(write(guarded, 0x58, "guard-tag"))), {64});
  std::vector<ChunkMetadata> before;
  for (const auto &target : targets_) {
    auto metadata = target->queryChunk(guarded);
    ASSERT_OK(metadata);
    before.push_back(*metadata);
  }

  auto io = write(created, 0x69, "written-tag");
  io.next = std::make_unique<UpdateIO>(readLock(guarded, "guard-tag"));
  auto &invalid = *io.next;
  invalid.offset = 1;
  invalid.length = 1;
  invalid.chunkSize = 4_KB;
  invalid.updateVer = ChunkVer{1};
  invalid.rdmabuf = net::RDMARemoteBuf(1, 1, {});
  invalid.desiredTag = "must-not-mutate";
  invalid.checksum = ChecksumInfo{ChecksumType::CRC32C, 1};
  invalid.maxAccessTimestamp = 1;
  invalid.accessTimestamp = AccessTimestamp{1};
  invalid.flags = UpdateFlags::PutChunk;
  const std::initializer_list<std::string_view> fields = {"offset",
                                                          "length",
                                                          "chunkSize",
                                                          "updateVer",
                                                          "rdmabuf",
                                                          "desiredTag",
                                                          "checksum",
                                                          "maxAccessTimestamp",
                                                          "accessTimestamp",
                                                          "flags"};

  auto writeResult = folly::coro::blockingWait(send(io));
  expectRejected(writeResult, StatusCode::kInvalidArg, 2);
  ASSERT_OK(writeResult);
  for (auto *item = &*writeResult; item != nullptr; item = item->next.get()) {
    ASSERT_ERROR(item->lengthInfo, StatusCode::kInvalidArg);
    expectInvalidReadLockError(item->lengthInfo.error(), fields);
  }

  UpdateReq req;
  req.payload = std::move(io);
  req.payload.updateVer = ChunkVer{1};
  req.tag = MessageTag{ClientId::random(), RequestId{1}, {ChannelId{1}, ChannelSeqNum{1}}};
  req.options.skipDeduplication = true;
  req.featureFlags = static_cast<uint32_t>(FeatureFlags::INLINEXMIT_ONLY);
  auto updateResult = folly::coro::blockingWait(messenger_->update(serverAddr(), req));
  ASSERT_ERROR(updateResult, StatusCode::kInvalidArg);
  expectInvalidReadLockError(updateResult.error(), fields);
  for (size_t i = 0; i < targets_.size(); ++i) {
    ASSERT_ERROR(targets_[i]->queryChunk(created), StorageCode::kChunkMetadataNotFound);
    auto after = targets_[i]->queryChunk(guarded);
    ASSERT_OK(after);
    EXPECT_EQ(*after, before[i]);
  }
  expectContents(guarded, 0x58);
}

INSTANTIATE_TEST_SUITE_P(Replicas, TestUpdateReadLock, ::testing::Values(1u, 3u), [](const auto &info) {
  return "Replicas" + std::to_string(info.param);
});

}  // namespace
}  // namespace hf3fs::storage
