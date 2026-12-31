#include <folly/experimental/coro/BlockingWait.h>
#include <memory>
#include <string>

#include "common/utils/Size.h"
#include "storage/service/TargetMap.h"
#include "storage/store/StorageTargets.h"
#include "storage/update/UpdateWorker.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage {
namespace {

class TestReadLockCommit : public ::testing::Test {
 protected:
  static constexpr TargetId kTargetId{0};
  static constexpr ChainVer kChainVer{7};
  static constexpr auto kChunkSize = 1_MB;

  void SetUp() override {
    config_.set_target_num_per_path(1);
    config_.set_target_paths({tmpPath_.path()});
    config_.set_allow_disk_without_uuid(true);

    StorageTargets::CreateConfig createConfig;
    createConfig.set_allow_disk_without_uuid(true);
    createConfig.set_target_ids({kTargetId});
    ASSERT_OK(targets_.create(createConfig));
    auto target = targetMap_.snapshot()->getTarget(kTargetId);
    ASSERT_OK(target);
    target_ = (*target)->storageTarget;

    workerConfig_.set_num_threads(1);
    workerConfig_.set_commit_threads_per_disk(1);
    worker_ = std::make_unique<UpdateWorker>(workerConfig_);
    ASSERT_OK(worker_->start(1));
  }

  void run(UpdateJob &job) {
    folly::coro::blockingWait(worker_->enqueue(&job));
    folly::coro::blockingWait(job.complete());
  }

  void persist(CommitContext &contexts) {
    UpdateJob persistJob(requestCtx_, contexts, {}, target_, UpdateJob::MetadataOp::Persist);
    run(persistJob);
    ASSERT_EQ(list_length(persistJob.result()), list_length(contexts));
    LIST_FOREACH(result, persistJob.result()) { ASSERT_OK(result->lengthInfo); }
  }

  CommitContext readLock(const ChunkId &chunkId) {
    CommitContext context;
    context.commitIO.key = {{target_->chainId(), kChainVer}, chunkId};
    context.commitIO.commitChainVer = kChainVer;
    context.isReadLock = true;
    return context;
  }

  folly::test::TemporaryDirectory tmpPath_;
  StorageTargets::Config config_;
  AtomicallyTargetMap targetMap_;
  StorageTargets targets_{config_, targetMap_};
  std::shared_ptr<StorageTarget> target_;
  UpdateWorker::Config workerConfig_;
  std::unique_ptr<UpdateWorker> worker_;
  ServiceRequestContext requestCtx_;
};

TEST_F(TestReadLockCommit, MixedBatchCommitsWriteBetweenReadLocks) {
  const ChunkId firstGuardId{0, 1};
  const ChunkId writeId{0, 2};
  const ChunkId lastGuardId{0, 3};
  auto contexts = readLock(firstGuardId);
  contexts.next = std::make_shared<CommitContext>();
  auto &writeContext = *contexts.next;
  writeContext.next = std::make_shared<CommitContext>(readLock(lastGuardId));

  UpdateIO write;
  write.key = {{target_->chainId(), kChainVer}, writeId};
  write.updateType = UpdateType::WRITE;
  write.updateVer = ChunkVer{1};
  write.chunkSize = kChunkSize;
  write.length = kChunkSize;
  std::string data(kChunkSize, 'R');
  UpdateJob writeJob(requestCtx_, write, writeContext, {}, target_);
  writeJob.state().data = reinterpret_cast<const uint8_t *>(data.data());
  run(writeJob);
  ASSERT_OK(writeJob.result().lengthInfo);
  ASSERT_EQ(writeJob.result().commitVer, ChunkVer{0});
  ASSERT_EQ(writeJob.result().updateVer, ChunkVer{1});

  writeContext.commitIO.key = write.key;
  writeContext.commitIO.commitVer = ChunkVer{1};
  writeContext.commitIO.commitChainVer = kChainVer;
  ASSERT_NO_FATAL_FAILURE(persist(contexts));
  ASSERT_TRUE(writeContext.chunk.has_chunk());
  ASSERT_RESULT_EQ(std::vector<ChunkId>{writeId}, target_->uncommitted());

  UpdateJob commitJob(requestCtx_, contexts, {}, target_);
  run(commitJob);
  EXPECT_FALSE(writeContext.chunk.has_chunk());
  ASSERT_EQ(list_length(commitJob.result()), 3);
  auto *result = &commitJob.result();
  for (size_t i = 0; i < 3; ++i, result = result->next.get()) {
    ASSERT_OK(result->lengthInfo);
    EXPECT_EQ(*result->lengthInfo, 0);
    EXPECT_EQ(result->commitChainVer, kChainVer);
    EXPECT_EQ(result->commitVer, i == 1 ? ChunkVer{1} : ChunkVer{0});
    EXPECT_EQ(result->updateVer, i == 1 ? ChunkVer{1} : ChunkVer{0});
  }

  auto metadata = target_->queryChunk(writeId);
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->commitVer, ChunkVer{1});
  EXPECT_EQ(metadata->updateVer, ChunkVer{1});
  EXPECT_EQ(metadata->chunkState, ChunkState::COMMIT);
  EXPECT_EQ(metadata->chainVer, kChainVer);
  EXPECT_EQ(metadata->size, kChunkSize);
  ASSERT_ERROR(target_->queryChunk(firstGuardId), StorageCode::kChunkMetadataNotFound);
  ASSERT_ERROR(target_->queryChunk(lastGuardId), StorageCode::kChunkMetadataNotFound);
}

TEST_F(TestReadLockCommit, PureReadLocksDoNotCreateChunks) {
  const ChunkId firstGuardId{0, 4};
  const ChunkId lastGuardId{0, 5};
  auto contexts = readLock(firstGuardId);
  contexts.next = std::make_shared<CommitContext>(readLock(lastGuardId));
  auto usedSize = target_->usedSize();

  ASSERT_NO_FATAL_FAILURE(persist(contexts));
  ASSERT_RESULT_EQ(std::vector<ChunkId>{}, target_->uncommitted());

  UpdateJob commitJob(requestCtx_, contexts, {}, target_);
  run(commitJob);
  ASSERT_EQ(list_length(commitJob.result()), 2);
  LIST_FOREACH(result, commitJob.result()) {
    ASSERT_OK(result->lengthInfo);
    EXPECT_EQ(*result->lengthInfo, 0);
    EXPECT_EQ(result->commitVer, ChunkVer{0});
    EXPECT_EQ(result->updateVer, ChunkVer{0});
    EXPECT_EQ(result->commitChainVer, kChainVer);
  }
  EXPECT_EQ(target_->usedSize(), usedSize);
  ASSERT_ERROR(target_->queryChunk(firstGuardId), StorageCode::kChunkMetadataNotFound);
  ASSERT_ERROR(target_->queryChunk(lastGuardId), StorageCode::kChunkMetadataNotFound);
}

TEST_F(TestReadLockCommit, MixedBatchPreservesPerItemCommitChainVer) {
  constexpr ChainVer kGuardChainVer{9};
  const ChunkId firstGuardId{0, 6};
  const ChunkId writeId{0, 7};
  const ChunkId lastGuardId{0, 8};
  auto contexts = readLock(firstGuardId);
  contexts.commitIO.commitChainVer = kGuardChainVer;
  contexts.next = std::make_shared<CommitContext>();
  auto &writeContext = *contexts.next;
  writeContext.next = std::make_shared<CommitContext>(readLock(lastGuardId));
  writeContext.next->commitIO.commitChainVer = kGuardChainVer;

  UpdateIO write;
  write.key = {{target_->chainId(), kChainVer}, writeId};
  write.updateType = UpdateType::WRITE;
  write.updateVer = ChunkVer{1};
  write.chunkSize = kChunkSize;
  write.length = kChunkSize;
  std::string data(kChunkSize, 'C');
  UpdateJob writeJob(requestCtx_, write, writeContext, {}, target_);
  writeJob.state().data = reinterpret_cast<const uint8_t *>(data.data());
  run(writeJob);
  ASSERT_OK(writeJob.result().lengthInfo);

  writeContext.commitIO.key = write.key;
  writeContext.commitIO.commitVer = ChunkVer{1};
  writeContext.commitIO.commitChainVer = kChainVer;
  ASSERT_NO_FATAL_FAILURE(persist(contexts));

  UpdateJob commitJob(requestCtx_, contexts, {}, target_);
  run(commitJob);
  ASSERT_EQ(list_length(commitJob.result()), 3);
  auto *result = &commitJob.result();
  for (size_t i = 0; i < 3; ++i, result = result->next.get()) {
    ASSERT_OK(result->lengthInfo);
    EXPECT_EQ(result->commitChainVer, i == 1 ? kChainVer : kGuardChainVer);
  }

  auto metadata = target_->queryChunk(writeId);
  ASSERT_OK(metadata);
  EXPECT_EQ(metadata->chainVer, kChainVer);
  ASSERT_ERROR(target_->queryChunk(firstGuardId), StorageCode::kChunkMetadataNotFound);
  ASSERT_ERROR(target_->queryChunk(lastGuardId), StorageCode::kChunkMetadataNotFound);
}

}  // namespace
}  // namespace hf3fs::storage
