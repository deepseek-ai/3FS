#include <folly/experimental/coro/BlockingWait.h>
#include <set>

#include "chunk_engine/src/cxx.rs.h"
#include "common/monitor/Monitor.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Size.h"
#include "fbs/storage/Common.h"
#include "storage/aio/AioReadWorker.h"
#include "storage/aio/BatchReadJob.h"
#include "storage/service/BufferPool.h"
#include "storage/service/TargetMap.h"
#include "storage/store/StorageTargets.h"
#include "storage/update/UpdateJob.h"
#include "storage/update/UpdateWorker.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

TEST(TestChunkEngine, RemovedConfigKeysAreIgnoredAndOmitted) {
  constexpr std::string_view oldSettings = R"(
cow_growth_ratio = 4
sync_on_persist = true
migrate_kv_store = true
force_persist = false
[file_store]
preopen_chunk_size_list = ["512KB"]
[meta_store]
allocate_size = "256MB"
[kv_store]
type = "LevelDB"
leveldb_block_cache_size = "8GB"
sync_when_write = false
)";
  StorageTarget::Config store;
  UpdateWorker::Config worker;
  store.set_exact_chunk_size(true);
  for (bool hotUpdate : {false, true}) {
    ASSERT_OK(store.update(oldSettings, hotUpdate));
    ASSERT_OK(worker.update(std::string_view{"persist_threads_per_disk = 4\nbg_num_threads = 8"}, hotUpdate));
    EXPECT_TRUE(store.exact_chunk_size());
    EXPECT_FALSE(store.kv_store().sync_when_write());
  }
  for (auto key : {"cow_growth_ratio",
                   "sync_on_persist",
                   "migrate_kv_store",
                   "force_persist",
                   "file_store",
                   "meta_store",
                   "kv_store.type",
                   "kv_store.leveldb_block_cache_size"}) {
    EXPECT_FALSE(store.find(key));
    EXPECT_EQ(store.toString().find(key), std::string::npos);
  }
  for (auto key : {"persist_threads_per_disk", "bg_num_threads"}) {
    EXPECT_FALSE(worker.find(key));
    EXPECT_EQ(worker.toString().find(key), std::string::npos);
  }
}

TEST(TestChunkEngine, ReadWrite) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(8, "");

  constexpr TargetId targetId{1};
  constexpr auto chunkSize = 512_KB;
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
  }

  {
    AtomicallyTargetMap targetMap;
    StorageTargets storageTargets(storageTargetConfig, targetMap);
    ASSERT_OK(storageTargets.load(executor));
    auto targetResult = targetMap.snapshot()->getTarget(targetId);
    ASSERT_OK(targetResult);
    auto storageTarget = (*targetResult)->storageTarget;

    UpdateWorker::Config updateWorkerConfig;
    UpdateWorker updateWorker(updateWorkerConfig);
    ASSERT_OK(updateWorker.start(1));

    BufferPool::Config bufferPoolConfig;
    bufferPoolConfig.set_rdmabuf_count(4);
    bufferPoolConfig.set_big_rdmabuf_count(1);
    bufferPoolConfig.set_update_reserve_ratio(0);
    BufferPool pool(bufferPoolConfig);
    ASSERT_OK(pool.init(executor));

    AioReadWorker::Config aioReadWorkerConfig;
    aioReadWorkerConfig.set_num_threads(1);
    AioReadWorker aioReadWorker(aioReadWorkerConfig);
    ASSERT_OK(aioReadWorker.start());

    // Exercise both legacy and ordered chunk IDs on the same engine.
    for (auto high : {0ul, 1ul << 63}) {
      auto chunkId = ChunkId(high, 1);

      ReadIO read;
      read.key.chunkId = chunkId;
      read.length = chunkSize;
      auto expectMissing = [&] {
        IOResult result;
        BatchReadJob batch(read, storageTarget.get(), result, ChecksumType::NONE);
        auto job = &batch.front();
        storageTarget->aioPrepareBatchRead(std::span(&job, 1));
        ASSERT_ERROR(job->state().preparedResult, StorageCode::kChunkMetadataNotFound);
      };
      ASSERT_NO_FATAL_FAILURE(expectMissing());

      CommitContext commitCtx;
      auto &commitIO = commitCtx.commitIO;

      // write a chunk.
      {
        UpdateIO writeIO;
        writeIO.key.chunkId = chunkId;
        writeIO.chunkSize = chunkSize;
        writeIO.length = chunkSize;
        writeIO.offset = 0;
        writeIO.updateVer = ChunkVer{1};
        writeIO.updateType = UpdateType::WRITE;

        auto data = reinterpret_cast<const uint8_t *>(dataBytes.data());
        writeIO.checksum = ChecksumInfo::create(ChecksumType::CRC32C, data, chunkSize);

        UpdateJob updateJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
        updateJob.state().data = data;

        folly::coro::blockingWait(updateWorker.enqueue(&updateJob));
        folly::coro::blockingWait(updateJob.complete());
        ASSERT_OK(updateJob.result().lengthInfo);
        ASSERT_EQ(updateJob.result().lengthInfo.value(), chunkSize);
      }

      // A normal read cannot see the new chunk before commit.
      ASSERT_NO_FATAL_FAILURE(expectMissing());

      // commit a chunk.
      {
        commitIO.commitVer = ChunkVer{1};
        commitIO.key.chunkId = chunkId;
        UpdateJob commitJob(requestCtx, commitCtx, {}, storageTarget);

        folly::coro::blockingWait(updateWorker.enqueue(&commitJob));
        folly::coro::blockingWait(commitJob.complete());
        ASSERT_OK(commitJob.result().lengthInfo);
      }

      {
        IOResult result;
        BatchReadJob batch(read, storageTarget.get(), result, ChecksumType::CRC32C);
        batch.setVerifyAllFragments();
        auto job = &batch.front();
        auto allocation = folly::coro::blockingWait(pool.allocate(1, 1, BufferPool::AllocationType::Normal));
        ASSERT_OK(allocation);
        auto buffer = allocation->allocate(chunkSize);
        ASSERT_OK(buffer);
        job->state().localbuf = std::move(*buffer);
        storageTarget->aioPrepareBatchRead(std::span(&job, 1));
        ASSERT_OK(job->state().preparedResult);
        folly::coro::blockingWait(aioReadWorker.enqueue(AioReadJobIterator(&batch)));
        folly::coro::blockingWait(batch.complete());
        ASSERT_RESULT_EQ(chunkSize, result.lengthInfo);
        EXPECT_EQ(job->buffer(), dataBytes);
      }

      auto metadata = storageTarget->queryChunk(chunkId);
      ASSERT_OK(metadata);
      ASSERT_EQ(metadata->size, chunkSize);
      // Range queries omit fragment checksums.
      metadata->fragmentChecksums.clear();
      for (const auto &range : {ChunkIdRange{ChunkId(high, 0), ChunkId(high + 1, 0), 128},
                                ChunkIdRange{chunkId, chunkId.incrementedAsBigEndian(), 128}}) {
        auto chunks = storageTarget->queryChunks(range);
        ASSERT_OK(chunks);
        ASSERT_EQ(chunks->size(), 1);
        EXPECT_EQ(chunks->front().first, chunkId);
        EXPECT_EQ(chunks->front().second, *metadata);
      }
    }

    ChunkMetaVector metadataVec;
    ASSERT_TRUE(storageTarget->getAllMetadata(metadataVec));
    ASSERT_EQ(metadataVec.size(), 2);
    ASSERT_GT(metadataVec.front().chunkId, metadataVec.back().chunkId);
  }
}

TEST(TestChunkEngine, UpdateLatencyMetrics) {
  folly::test::TemporaryDirectory tmpPath;
  constexpr TargetId targetId{0};
  constexpr auto chunkSize = 512_KB;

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
  const auto targetPath = (*targetResult)->storageTarget->path();
  constexpr std::string_view diskModel = "0123456789ABCDEF-extra";
  constexpr std::string_view modelTag = "0123456789ABCDEF";
  auto &engine = const_cast<chunk_engine::Engine &>(*targets.engines().front());
  auto storageTarget =
      StorageTarget::enable_shared_from_this::create(storageTargetConfig.storage_target(), 0, engine, diskModel);
  ASSERT_OK(storageTarget->load(targetPath));
  // Loading must preserve the preprocessed model, while read metrics retain their existing tags.
  EXPECT_EQ(storageTarget->writeTag(), monitor::instanceTagSet("0", std::string(modelTag)));
  EXPECT_EQ(storageTarget->tag(), monitor::instanceTagSet("0"));
  for (std::string_view model : {"short-model", ""}) {
    auto target =
        StorageTarget::enable_shared_from_this::create(storageTargetConfig.storage_target(), 0, engine, model);
    ASSERT_OK(target->load(targetPath));
    EXPECT_EQ(target->writeTag(), monitor::instanceTagSet("0", std::string(model)));
  }

  UpdateWorker::Config updateWorkerConfig;
  UpdateWorker updateWorker(updateWorkerConfig);
  ASSERT_OK(updateWorker.start(1));

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  ServiceRequestContext requestCtx;
  const std::vector<uint8_t> data(27, 0xAB);
  const std::set<std::string> recorderNames{"storage.engine_update.meta_lock",
                                            "storage.engine_update.meta_lookup",
                                            "storage.allocate_chunk",
                                            "storage.engine_update.read",
                                            "storage.pwrite"};
  const std::set<std::string> mainRecorderNames{"storage.engine_update",
                                                "storage.engine_remove",
                                                "storage.engine_truncate",
                                                "storage.engine_batch_commit"};
  auto checkWriteTags = [&](const monitor::Sample &sample) {
    SCOPED_TRACE(sample.name);
    auto instance = sample.tags.find("instance");
    ASSERT_NE(instance, sample.tags.end());
    EXPECT_EQ(instance->second, std::to_string(storageTarget->diskIndex()));
    auto model = sample.tags.find("tag");
    ASSERT_NE(model, sample.tags.end());
    EXPECT_EQ(model->second, modelTag);
    for (const auto &[name, value] : sample.tags) {
      EXPECT_TRUE(name == "instance" || name == "tag" || name == "host" || name == "pod" ||
                  (name == "statusCode" && sample.name.ends_with(".fails")))
          << name;
    }
  };
  auto checkMetrics = [&](const std::vector<monitor::Sample> &samples, const std::set<std::string> &expectedSamples) {
    std::set<std::string> found;
    for (const auto &sample : samples) {
      auto separator = sample.name.rfind('.');
      auto recorderName = sample.name.substr(0, separator);
      auto suffix = sample.name.substr(separator + 1);
      if (sample.name.starts_with("storage.chunk_engine.") || sample.name.starts_with("storage.engine_batch_commit.") ||
          sample.name == "storage.pwrite.bytes" || sample.name == "storage.write_batch.bytes" ||
          sample.name == "storage.user_write.bytes" ||
          (mainRecorderNames.contains(recorderName) &&
           (suffix == "dist" || suffix == "inline_dist" || suffix == "write_batch_size"))) {
        checkWriteTags(sample);
      }
      if (!mainRecorderNames.contains(recorderName) ||
          (suffix != "total" && suffix != "current" && suffix != "succ_latency" && suffix != "fail_latency" &&
           suffix != "fails")) {
        continue;
      }
      SCOPED_TRACE(sample.name);
      EXPECT_TRUE(found.insert(sample.name).second);
      checkWriteTags(sample);
      if (sample.isDistribution()) {
        EXPECT_EQ(sample.dist().cnt, 1);
        EXPECT_GE(sample.dist().sum, 0);
      } else if (sample.name.ends_with(".total") || sample.name.ends_with(".fails")) {
        EXPECT_EQ(sample.number(), 1);
      }
    }
    EXPECT_EQ(found, expectedSamples);
  };
  auto exerciseWrite = [&](ChunkId chunkId,
                           UpdateFlags flags,
                           const ETag &expectedTag,
                           status_code_t expectedCode,
                           const std::set<std::string> &expectedRecorders,
                           uint32_t offset = 0) {
    SCOPED_TRACE(fmt::format("chunk {}, offset {}", chunkId, offset));
    std::vector<monitor::Sample> samples;
    collector.collectAll(0, samples, false);
    samples.clear();

    UpdateIO writeIO;
    writeIO.key.chunkId = chunkId;
    writeIO.chunkSize = chunkSize;
    writeIO.length = data.size();
    writeIO.offset = offset;
    writeIO.updateVer = ChunkVer{0};
    writeIO.updateType = UpdateType::WRITE;
    writeIO.flags = flags;
    writeIO.expectedTag = expectedTag;
    writeIO.checksum = ChecksumInfo::create(ChecksumType::CRC32C, data.data(), data.size());
    CommitContext commitCtx;
    UpdateJob writeJob(requestCtx, writeIO, commitCtx, {}, storageTarget);
    writeJob.state().data = data.data();
    folly::coro::blockingWait(updateWorker.enqueue(&writeJob));
    folly::coro::blockingWait(writeJob.complete());
    if (expectedCode == StatusCode::kOK) {
      ASSERT_OK(writeJob.result().lengthInfo);
    } else {
      ASSERT_ERROR(writeJob.result().lengthInfo, expectedCode);
    }

    collector.collectAll(0, samples, false);
    std::set<std::string> expectedSamples{"storage.engine_update.total"};
    if (expectedCode == StatusCode::kOK) {
      expectedSamples.insert("storage.engine_update.succ_latency");
    } else {
      expectedSamples.insert("storage.engine_update.fails");
      expectedSamples.insert("storage.engine_update.fail_latency");
    }
    checkMetrics(samples, expectedSamples);
    std::set<std::string> totals;
    std::set<std::string> latencies;
    for (const auto &sample : samples) {
      if (sample.name == "storage.engine_update.fails") {
        EXPECT_NE(expectedCode, StatusCode::kOK);
        auto statusCode = sample.tags.find("statusCode");
        ASSERT_NE(statusCode, sample.tags.end());
        EXPECT_EQ(statusCode->second, StatusCode::toString(expectedCode));
      }
      EXPECT_NE(sample.name,
                expectedCode == StatusCode::kOK ? "storage.engine_update.fail_latency"
                                                : "storage.engine_update.succ_latency");
      auto recorderName = sample.name.substr(0, sample.name.rfind('.'));
      if (!recorderNames.contains(recorderName) ||
          (!sample.name.ends_with(".total") && !sample.name.ends_with(".succ_latency"))) {
        continue;
      }
      SCOPED_TRACE(sample.name);
      checkWriteTags(sample);
      if (sample.name.ends_with(".total")) {
        EXPECT_TRUE(totals.insert(recorderName).second);
        ASSERT_TRUE(sample.isNumber());
        EXPECT_EQ(sample.number(), 1);
      } else {
        EXPECT_TRUE(latencies.insert(recorderName).second);
        ASSERT_TRUE(sample.isDistribution());
        EXPECT_EQ(sample.dist().cnt, 1);
        EXPECT_GE(sample.dist().sum, 0);
      }
    }
    EXPECT_EQ(totals, expectedRecorders);
    EXPECT_EQ(latencies, expectedRecorders);

    if (expectedCode == StatusCode::kOK) {
      commitCtx.commitIO.key = writeIO.key;
      commitCtx.commitIO.commitVer = writeJob.result().updateVer;
      for (auto op : {UpdateJob::MetadataOp::Persist, UpdateJob::MetadataOp::Commit}) {
        UpdateJob job(requestCtx, commitCtx, {}, storageTarget, op);
        folly::coro::blockingWait(updateWorker.enqueue(&job));
        folly::coro::blockingWait(job.complete());
        ASSERT_OK(job.result().lengthInfo);
        samples.clear();
        collector.collectAll(0, samples, false);
        checkMetrics(samples, {"storage.engine_batch_commit.total", "storage.engine_batch_commit.succ_latency"});
      }
    }
  };

  // Data writes and tail zero-fill together contribute one pwrite latency sample.
  exerciseWrite(ChunkId{1, 1},
                {},
                {},
                StatusCode::kOK,
                {"storage.engine_update.meta_lock",
                 "storage.engine_update.meta_lookup",
                 "storage.allocate_chunk",
                 "storage.pwrite"});
  // Appending to an unaligned committed chunk reads its tail without allocating.
  exerciseWrite(ChunkId{1, 1},
                {},
                {},
                StatusCode::kOK,
                {"storage.engine_update.meta_lock",
                 "storage.engine_update.meta_lookup",
                 "storage.engine_update.read",
                 "storage.pwrite"},
                data.size());
  // Failed updates report the overall error and latency without stage samples.
  exerciseWrite(ChunkId{1, 2}, {}, "missing-tag", StorageCode::kChunkMetadataNotFound, {});
  // Inline updates report metadata work without disk allocation, reads, or writes.
  exerciseWrite(ChunkId{1, 3},
                UpdateFlags::InlineChunk,
                {},
                StatusCode::kOK,
                {"storage.engine_update.meta_lock", "storage.engine_update.meta_lookup"});
}

}  // namespace
}  // namespace hf3fs::storage::test
