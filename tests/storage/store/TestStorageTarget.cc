#include <folly/experimental/coro/BlockingWait.h>

#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Size.h"
#include "fbs/storage/Common.h"
#include "storage/service/TargetMap.h"
#include "storage/store/StorageTargets.h"
#include "storage/update/UpdateWorker.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage {
namespace {

TEST(TestLocalTargetStateManager, UpdateLocalState) {
  using LS = enum hf3fs::flat::LocalTargetState;
  using PS = enum hf3fs::flat::PublicTargetState;

  ASSERT_EQ(TargetMap::updateLocalState(LS::ONLINE, PS::SERVING), LS::UPTODATE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::ONLINE, PS::LASTSRV), LS::ONLINE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::ONLINE, PS::SYNCING), LS::ONLINE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::ONLINE, PS::WAITING), LS::ONLINE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::ONLINE, PS::OFFLINE), LS::ONLINE);

  ASSERT_EQ(TargetMap::updateLocalState(LS::UPTODATE, PS::SERVING), LS::UPTODATE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::UPTODATE, PS::LASTSRV), LS::OFFLINE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::UPTODATE, PS::SYNCING), LS::UPTODATE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::UPTODATE, PS::WAITING), LS::OFFLINE);
  ASSERT_EQ(TargetMap::updateLocalState(LS::UPTODATE, PS::OFFLINE), LS::OFFLINE);
}

TEST(TestStorageTarget, Uncommitted) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(8, "");

  const auto chunkId = ChunkId{12345, 12345};
  constexpr TargetId targetId{0};
  constexpr auto chunkSize = 1_MB;
  std::string dataBytes(chunkSize, 'B');
  ServiceRequestContext requestCtx;

  StorageTargets::Config storageTargetConfig;
  storageTargetConfig.storage_target().set_use_64kib_extents(true);
  storageTargetConfig.set_target_num_per_path(1);
  storageTargetConfig.set_target_paths({tmpPath.path()});
  storageTargetConfig.set_allow_disk_without_uuid(true);

  {
    StorageTargets::CreateConfig createConfig;
    createConfig.set_allow_disk_without_uuid(true);
    createConfig.set_target_ids({targetId});

    AtomicallyTargetMap targetMap;
    StorageTargets targets(storageTargetConfig, targetMap);
    ASSERT_OK(targets.create(createConfig));

    auto targetResult = targetMap.snapshot()->getTarget(targetId);
    ASSERT_OK(targetResult);
    auto storageTarget = (*targetResult)->storageTarget;

    UpdateWorker::Config updateWorkerConfig;
    UpdateWorker updateWorker(updateWorkerConfig);
    ASSERT_OK(updateWorker.start(1));

    CommitContext commitCtx;
    auto &commitIO = commitCtx.commitIO;
    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = chunkSize;
    writeIO.offset = 0;
    writeIO.updateVer = ChunkVer{1};
    writeIO.updateType = UpdateType::WRITE;

    UpdateJob updateJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    updateJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());

    folly::coro::blockingWait(updateWorker.enqueue(&updateJob));
    folly::coro::blockingWait(updateJob.complete());
    ASSERT_OK(updateJob.result().lengthInfo);
    ASSERT_EQ(updateJob.result().lengthInfo.value(), chunkSize);
    ASSERT_EQ(updateJob.result().commitVer, ChunkVer{0});
    ASSERT_EQ(updateJob.result().updateVer, ChunkVer{1});

    // commit it.
    commitIO.commitVer = ChunkVer{1};
    commitIO.key.chunkId = chunkId;
    UpdateJob commitJob(requestCtx, commitCtx, {}, storageTarget);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob));
    folly::coro::blockingWait(commitJob.complete());
    ASSERT_OK(commitJob.result().lengthInfo);
    ASSERT_EQ(commitJob.result().commitVer, ChunkVer{1});
    ASSERT_EQ(commitJob.result().updateVer, ChunkVer{1});

    // write again.
    writeIO.updateVer = ChunkVer{2};
    UpdateJob updateJob2(requestCtx, writeIO, commitCtx, {}, storageTarget);
    updateJob2.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());
    folly::coro::blockingWait(updateWorker.enqueue(&updateJob2));
    folly::coro::blockingWait(updateJob2.complete());
    ASSERT_OK(updateJob2.result().lengthInfo);
    ASSERT_EQ(updateJob2.result().lengthInfo.value(), chunkSize);
    ASSERT_EQ(updateJob2.result().commitVer, ChunkVer{1});
    ASSERT_EQ(updateJob2.result().updateVer, ChunkVer{2});

    UpdateJob persistJob(requestCtx, commitCtx, {}, storageTarget, UpdateJob::MetadataOp::Persist);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    folly::coro::blockingWait(updateWorker.enqueue(&persistJob));
    folly::coro::blockingWait(persistJob.complete());
    ASSERT_OK(persistJob.result().lengthInfo);
  }

  {
    AtomicallyTargetMap targetMap;
    StorageTargets storageTargets(storageTargetConfig, targetMap);
    ASSERT_OK(storageTargets.load(executor));

    auto targetResult = targetMap.snapshot()->getTarget(targetId);
    ASSERT_OK(targetResult);
    auto storageTarget = (*targetResult)->storageTarget;

    ASSERT_RESULT_EQ(std::vector<ChunkId>{chunkId}, storageTarget->uncommitted());

    ASSERT_OK(storageTarget->resetUncommitted(ChainVer{1}));

    auto metaResult = storageTarget->queryChunk(chunkId);
    ASSERT_OK(metaResult);
    EXPECT_EQ(metaResult->commitVer, ChunkVer{2});
    EXPECT_EQ(metaResult->chainVer, ChainVer{1});
  }

  {
    AtomicallyTargetMap targetMap;
    StorageTargets storageTargets(storageTargetConfig, targetMap);
    ASSERT_OK(storageTargets.load(executor));

    auto targetResult = targetMap.snapshot()->getTarget(targetId);
    ASSERT_OK(targetResult);
    auto storageTarget = (*targetResult)->storageTarget;

    ASSERT_RESULT_EQ(std::vector<ChunkId>{}, storageTarget->uncommitted());
  }
}

TEST(TestStorageTarget, RemoveWithExpectedTag) {
  folly::test::TemporaryDirectory tmpPath;

  const auto chunkId = ChunkId{12345, 12345};
  constexpr TargetId targetId{0};
  constexpr auto chunkSize = 1_MB;
  std::string dataBytes(chunkSize, 'B');
  ServiceRequestContext requestCtx;

  StorageTargets::Config storageTargetConfig;
  storageTargetConfig.storage_target().set_use_64kib_extents(true);
  storageTargetConfig.set_target_num_per_path(1);
  storageTargetConfig.set_target_paths({tmpPath.path()});
  storageTargetConfig.set_allow_disk_without_uuid(true);

  StorageTargets::CreateConfig createConfig;
  createConfig.set_allow_disk_without_uuid(true);
  createConfig.set_target_ids({targetId});

  AtomicallyTargetMap targetMap;
  StorageTargets targets(storageTargetConfig, targetMap);
  ASSERT_OK(targets.create(createConfig));

  auto targetResult = targetMap.snapshot()->getTarget(targetId);
  ASSERT_OK(targetResult);
  auto storageTarget = (*targetResult)->storageTarget;

  UpdateWorker::Config updateWorkerConfig;
  UpdateWorker updateWorker(updateWorkerConfig);
  ASSERT_OK(updateWorker.start(1));

  CommitContext commitCtx;
  auto &commitIO = commitCtx.commitIO;

  // 1. write data to chunk.
  {
    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = chunkSize;
    writeIO.offset = 0;
    writeIO.updateVer = ChunkVer{1};
    writeIO.updateType = UpdateType::WRITE;
    writeIO.desiredTag = "e-tag";

    UpdateJob updateJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    updateJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());

    folly::coro::blockingWait(updateWorker.enqueue(&updateJob));
    folly::coro::blockingWait(updateJob.complete());
    ASSERT_OK(updateJob.result().lengthInfo);
    ASSERT_EQ(updateJob.result().lengthInfo.value(), chunkSize);
    ASSERT_EQ(updateJob.result().commitVer, ChunkVer{0});
    ASSERT_EQ(updateJob.result().updateVer, ChunkVer{1});

    commitIO.commitVer = ChunkVer{1};
    commitIO.key.chunkId = chunkId;
    UpdateJob commitJob(requestCtx, commitCtx, {}, storageTarget);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob));
    folly::coro::blockingWait(commitJob.complete());
    ASSERT_OK(commitJob.result().lengthInfo);
    ASSERT_EQ(commitJob.result().commitVer, ChunkVer{1});
    ASSERT_EQ(commitJob.result().updateVer, ChunkVer{1});
    ASSERT_EQ(commitJob.result().etag, "e-tag");
  }

  auto metaResult = storageTarget->queryChunk(chunkId);
  ASSERT_OK(metaResult);
  ASSERT_EQ(metaResult->etag, "e-tag");

  // 2. remove this chunk.
  {
    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = chunkSize;
    writeIO.offset = 0;
    writeIO.updateVer = ChunkVer{2};
    writeIO.updateType = UpdateType::REMOVE;

    {
      writeIO.expectedTag = "mismatch";
      UpdateJob updateJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
      updateJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());

      folly::coro::blockingWait(updateWorker.enqueue(&updateJob));
      folly::coro::blockingWait(updateJob.complete());
      ASSERT_FALSE(updateJob.result().lengthInfo);
      ASSERT_EQ(updateJob.result().lengthInfo.error().code(), StorageCode::kChunkETagMismatch);
      writeIO.expectedTag = "e-tag";
    }

    UpdateJob updateJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    updateJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());

    folly::coro::blockingWait(updateWorker.enqueue(&updateJob));
    folly::coro::blockingWait(updateJob.complete());
    ASSERT_OK(updateJob.result().lengthInfo);
    ASSERT_EQ(updateJob.result().commitVer, ChunkVer{1});
    ASSERT_EQ(updateJob.result().updateVer, ChunkVer{2});

    commitIO.commitVer = ChunkVer{2};
    commitIO.key.chunkId = chunkId;
    UpdateJob commitJob(requestCtx, commitCtx, {}, storageTarget);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob));
    folly::coro::blockingWait(commitJob.complete());
    ASSERT_OK(commitJob.result().lengthInfo);
    ASSERT_EQ(commitJob.result().commitVer, ChunkVer{2});
    ASSERT_EQ(commitJob.result().updateVer, ChunkVer{2});

    {
      // remove non-existent chunk again.
      writeIO.updateVer = ChunkVer{3};
      UpdateJob updateJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
      updateJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());

      folly::coro::blockingWait(updateWorker.enqueue(&updateJob));
      folly::coro::blockingWait(updateJob.complete());
      ASSERT_FALSE(updateJob.result().lengthInfo);
      ASSERT_EQ(updateJob.result().lengthInfo.error().code(), StorageCode::kChunkMetadataNotFound);
    }
  }

  ASSERT_ERROR(storageTarget->queryChunk(chunkId), StorageCode::kChunkMetadataNotFound);
}

// Tests for UpdateFlags::TagMatchOrCreate:
// When expected_tag is non-empty and the chunk does not exist, bypass the ETag check and proceed
// as a creation.  If the chunk already exists, the normal expected_tag comparison is enforced.
TEST(TestStorageTarget, TagMatchOrCreate) {
  folly::test::TemporaryDirectory tmpPath;

  const auto chunkId = ChunkId{12345, 99999};
  constexpr TargetId targetId{0};
  constexpr auto chunkSize = 1_MB;
  std::string dataBytes(chunkSize, 'C');
  ServiceRequestContext requestCtx;

  StorageTargets::Config storageTargetConfig;
  storageTargetConfig.storage_target().set_use_64kib_extents(true);
  storageTargetConfig.set_target_num_per_path(1);
  storageTargetConfig.set_target_paths({tmpPath.path()});
  storageTargetConfig.set_allow_disk_without_uuid(true);

  StorageTargets::CreateConfig createConfig;
  createConfig.set_allow_disk_without_uuid(true);
  createConfig.set_target_ids({targetId});

  AtomicallyTargetMap targetMap;
  StorageTargets targets(storageTargetConfig, targetMap);
  ASSERT_OK(targets.create(createConfig));

  auto targetResult = targetMap.snapshot()->getTarget(targetId);
  ASSERT_OK(targetResult);
  auto storageTarget = (*targetResult)->storageTarget;

  UpdateWorker::Config updateWorkerConfig;
  UpdateWorker updateWorker(updateWorkerConfig);
  ASSERT_OK(updateWorker.start(1));

  CommitContext commitCtx;
  auto &commitIO = commitCtx.commitIO;

  // Case 1: chunk does not exist + TagMatchOrCreate + any expected_tag → succeeds (creates chunk).
  {
    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = chunkSize;
    writeIO.offset = 0;
    writeIO.updateVer = ChunkVer{1};
    writeIO.updateType = UpdateType::WRITE;
    writeIO.expectedTag = "any-tag";
    writeIO.desiredTag = "first-tag";
    writeIO.flags = UpdateFlags::TagMatchOrCreate;

    UpdateJob writeJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    writeJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());
    folly::coro::blockingWait(updateWorker.enqueue(&writeJob));
    folly::coro::blockingWait(writeJob.complete());
    ASSERT_OK(writeJob.result().lengthInfo);  // TagMatchOrCreate: non-existent chunk should be created
    ASSERT_EQ(writeJob.result().updateVer, ChunkVer{1});

    commitIO.key.chunkId = chunkId;
    commitIO.commitVer = ChunkVer{1};
    UpdateJob commitJob1(requestCtx, commitCtx, {}, storageTarget);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob1));
    folly::coro::blockingWait(commitJob1.complete());
    ASSERT_OK(commitJob1.result().lengthInfo);
    ASSERT_EQ(commitJob1.result().etag, "first-tag");

    auto metaResult = storageTarget->queryChunk(chunkId);
    ASSERT_OK(metaResult);
    ASSERT_EQ(metaResult->etag, "first-tag");
  }

  // Case 2: chunk exists + TagMatchOrCreate + correct expected_tag → succeeds normally.
  {
    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = chunkSize;
    writeIO.offset = 0;
    writeIO.updateVer = ChunkVer{2};
    writeIO.updateType = UpdateType::WRITE;
    writeIO.expectedTag = "first-tag";
    writeIO.desiredTag = "second-tag";
    writeIO.flags = UpdateFlags::TagMatchOrCreate;

    UpdateJob writeJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    writeJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());
    folly::coro::blockingWait(updateWorker.enqueue(&writeJob));
    folly::coro::blockingWait(writeJob.complete());
    ASSERT_OK(writeJob.result().lengthInfo);  // TagMatchOrCreate: existing chunk with correct tag should succeed

    commitIO.key.chunkId = chunkId;
    commitIO.commitVer = ChunkVer{2};
    UpdateJob commitJob2(requestCtx, commitCtx, {}, storageTarget);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob2));
    folly::coro::blockingWait(commitJob2.complete());
    ASSERT_OK(commitJob2.result().lengthInfo);
    ASSERT_EQ(commitJob2.result().etag, "second-tag");

    auto metaResult = storageTarget->queryChunk(chunkId);
    ASSERT_OK(metaResult);
    ASSERT_EQ(metaResult->etag, "second-tag");
  }

  // Case 3: chunk exists + TagMatchOrCreate + wrong expected_tag → fails with kChunkETagMismatch.
  {
    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = chunkSize;
    writeIO.offset = 0;
    writeIO.updateVer = ChunkVer{3};
    writeIO.updateType = UpdateType::WRITE;
    writeIO.expectedTag = "wrong-tag";
    writeIO.desiredTag = "third-tag";
    writeIO.flags = UpdateFlags::TagMatchOrCreate;

    UpdateJob writeJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    writeJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());
    folly::coro::blockingWait(updateWorker.enqueue(&writeJob));
    folly::coro::blockingWait(writeJob.complete());
    ASSERT_FALSE(writeJob.result().lengthInfo) << "TagMatchOrCreate: existing chunk with wrong tag should fail";
    ASSERT_EQ(writeJob.result().lengthInfo.error().code(), StorageCode::kChunkETagMismatch);
  }

  // Case 4: chunk does not exist + no TagMatchOrCreate + any expected_tag → fails with kChunkETagMismatch.
  // Remove the existing chunk first.
  {
    UpdateIO removeIO;
    removeIO.key.chunkId = chunkId;
    removeIO.updateType = UpdateType::REMOVE;
    removeIO.updateVer = ChunkVer{3};
    removeIO.expectedTag = "second-tag";

    UpdateJob removeJob(requestCtx, removeIO, commitCtx, {}, storageTarget);
    removeJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());
    folly::coro::blockingWait(updateWorker.enqueue(&removeJob));
    folly::coro::blockingWait(removeJob.complete());
    ASSERT_OK(removeJob.result().lengthInfo);

    commitIO.key.chunkId = chunkId;
    commitIO.commitVer = ChunkVer{3};
    UpdateJob commitJob3(requestCtx, commitCtx, {}, storageTarget);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob3));
    folly::coro::blockingWait(commitJob3.complete());
    ASSERT_OK(commitJob3.result().lengthInfo);
  }

  {
    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = chunkSize;
    writeIO.offset = 0;
    // Use updateVer=0 so the engine auto-selects commitVer+1 (=1 for a non-existent chunk),
    // letting the version check pass and reaching the ETag check.
    writeIO.updateVer = ChunkVer{0};
    writeIO.updateType = UpdateType::WRITE;
    writeIO.expectedTag = "any-tag";
    writeIO.desiredTag = "new-tag";
    // flags intentionally left as default (no TagMatchOrCreate)

    UpdateJob writeJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    writeJob.state().data = reinterpret_cast<const uint8_t *>(dataBytes.data());
    folly::coro::blockingWait(updateWorker.enqueue(&writeJob));
    folly::coro::blockingWait(writeJob.complete());
    ASSERT_FALSE(writeJob.result().lengthInfo);
    // Without TagMatchOrCreate, writing to a non-existent chunk with a non-empty expectedTag is
    // reported as kChunkMetadataNotFound (the C++ bridge converts kChunkETagMismatch +
    // out_non_existent → kChunkMetadataNotFound to distinguish "chunk missing" from "tag mismatch
    // on an existing chunk").
    ASSERT_EQ(writeJob.result().lengthInfo.error().code(), StorageCode::kChunkMetadataNotFound);
  }
}

}  // namespace
}  // namespace hf3fs::storage
