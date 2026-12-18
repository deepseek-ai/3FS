#include <algorithm>
#include <array>
#include <folly/FileUtil.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <limits>
#include <unistd.h>

#include "common/utils/Size.h"
#include "storage/aio/AioReadWorker.h"
#include "storage/service/TargetMap.h"
#include "storage/store/StorageTarget.h"
#include "storage/update/UpdateWorker.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

TEST(TestChunkEngine, Fixed64KiBExtentsHotUpdate) {
  folly::test::TemporaryDirectory tmpPath;
  constexpr TargetId targetId{0};
  const ChunkId chunkId{1, 1};
  constexpr uint32_t chunkSize = 256_KB;

  StorageTargets::Config config;
  EXPECT_FALSE(config.storage_target().use_64kib_extents());
  config.set_target_num_per_path(1);
  config.set_target_paths({tmpPath.path()});
  config.set_allow_disk_without_uuid(true);
  StorageTargets::CreateConfig createConfig;
  createConfig.set_allow_disk_without_uuid(true);
  createConfig.set_target_ids({targetId});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.create(createConfig));
  auto targetResult = targetMap.snapshot()->getTarget(targetId);
  ASSERT_OK(targetResult);
  auto target = (*targetResult)->storageTarget;

  UpdateWorker::Config updateConfig;
  UpdateWorker updateWorker(updateConfig);
  ASSERT_OK(updateWorker.start(1));
  ServiceRequestContext requestCtx;

  auto write = [&](uint32_t offset, std::string_view data, UpdateFlags flags = {}) {
    UpdateIO io;
    io.key.chunkId = chunkId;
    io.chunkSize = chunkSize;
    io.offset = offset;
    io.length = data.size();
    io.updateType = UpdateType::WRITE;
    io.flags = flags;
    io.checksum = ChecksumInfo::create(ChecksumType::CRC32C, data);
    CommitContext commit;
    UpdateJob update(requestCtx, io, commit, {}, target);
    update.state().data = reinterpret_cast<const uint8_t *>(data.data());
    folly::coro::blockingWait(updateWorker.enqueue(&update));
    folly::coro::blockingWait(update.complete());
    ASSERT_OK(update.result().lengthInfo);

    commit.commitIO.key = io.key;
    commit.commitIO.commitVer = update.result().updateVer;
    UpdateJob commitJob(requestCtx, commit, {}, target);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob));
    folly::coro::blockingWait(commitJob.complete());
    ASSERT_OK(commitJob.result().lengthInfo);
  };

  std::string expected(128_KB + 17, 'a');
  auto checkRead = [&](const std::vector<uint32_t> &capacities) {
    ReadIO read;
    read.key.chunkId = chunkId;
    read.length = chunkSize;
    IOResult result;
    BatchReadJob batch(read, nullptr, result, ChecksumType::CRC32C);
    auto job = &batch.front();
    job->state().storageTarget = target.get();
    target->aioPrepareBatchRead(std::span(&job, 1));
    ASSERT_OK(job->state().preparedResult);
    ASSERT_EQ(job->state().dataLength, expected.size());

    const auto extents = job->state().chunkHolder.chunk()->read_extents();
    ASSERT_EQ(extents.size(), capacities.size());
    std::string actual(expected.size(), '\0');
    size_t offset = 0;
    for (size_t i = 0; i < extents.size(); ++i) {
      const auto &extent = extents[i];
      EXPECT_EQ(extent.length, capacities[i]);
      const auto length = std::min<size_t>(extent.length, actual.size() - offset);
      ASSERT_EQ(folly::preadFull(extent.normal_fd, actual.data() + offset, length, extent.offset),
                static_cast<ssize_t>(length));
      offset += length;
    }
    ASSERT_EQ(offset, actual.size());
    EXPECT_EQ(actual, expected);
  };

  ASSERT_NO_FATAL_FAILURE(write(0, expected));
  ASSERT_NO_FATAL_FAILURE(checkRead({chunkSize}));

  ASSERT_OK(config.update(std::string_view{"[storage_target]\nuse_64kib_extents = true"}, true));
  constexpr uint32_t offset = 64_KB - 3;
  constexpr std::string_view replacement = "enabled";
  ASSERT_NO_FATAL_FAILURE(write(offset, replacement));
  expected.replace(offset, replacement.size(), replacement);
  ASSERT_NO_FATAL_FAILURE(checkRead({64_KB, 64_KB, 64_KB}));

  ASSERT_NO_FATAL_FAILURE(write(offset, replacement, UpdateFlags::ExactChunkSize));
  ASSERT_NO_FATAL_FAILURE(checkRead({132_KB}));
  ASSERT_NO_FATAL_FAILURE(write(offset, replacement));
  ASSERT_NO_FATAL_FAILURE(checkRead({64_KB, 64_KB, 64_KB}));

  ASSERT_OK(config.update(std::string_view{"[storage_target]\nuse_64kib_extents = false"}, true));
  ASSERT_NO_FATAL_FAILURE(checkRead({64_KB, 64_KB, 64_KB}));
  ASSERT_NO_FATAL_FAILURE(write(0, "off"));
  expected.replace(0, 3, "off");
  ASSERT_NO_FATAL_FAILURE(checkRead({chunkSize}));
}

TEST(TestChunkEngine, AppendOptimizationHotUpdate) {
  folly::test::TemporaryDirectory tmpPath;
  constexpr TargetId targetId{0};
  const ChunkId chunkId{1, 1};
  constexpr uint32_t chunkSize = 512_KB;

  StorageTargets::Config config;
  EXPECT_FALSE(config.storage_target().enable_append_optimization());
  config.storage_target().set_enable_append_optimization(true);
  config.set_target_num_per_path(1);
  config.set_target_paths({tmpPath.path()});
  config.set_allow_disk_without_uuid(true);
  StorageTargets::CreateConfig createConfig;
  createConfig.set_allow_disk_without_uuid(true);
  createConfig.set_target_ids({targetId});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.create(createConfig));
  auto targetResult = targetMap.snapshot()->getTarget(targetId);
  ASSERT_OK(targetResult);
  auto target = (*targetResult)->storageTarget;

  UpdateWorker::Config updateConfig;
  UpdateWorker updateWorker(updateConfig);
  ASSERT_OK(updateWorker.start(1));
  AioReadWorker::Config aioConfig;
  aioConfig.set_num_threads(1);
  AioReadWorker worker(aioConfig);
  ASSERT_OK(worker.start());
  ServiceRequestContext requestCtx;
  std::string expected;
  auto append = [&](uint32_t end) {
    std::string data(end - expected.size(), static_cast<char>('a' + expected.size() % 23));
    UpdateIO io;
    io.key.chunkId = chunkId;
    io.chunkSize = chunkSize;
    io.offset = expected.size();
    io.length = data.size();
    io.updateType = UpdateType::WRITE;
    io.checksum = ChecksumInfo::create(ChecksumType::CRC32C, data);
    CommitContext commit;
    UpdateJob update(requestCtx, io, commit, {}, target);
    update.state().data = reinterpret_cast<const uint8_t *>(data.data());
    folly::coro::blockingWait(updateWorker.enqueue(&update));
    folly::coro::blockingWait(update.complete());
    ASSERT_OK(update.result().lengthInfo);
    commit.commitIO.key = io.key;
    commit.commitIO.commitVer = update.result().updateVer;
    UpdateJob commitJob(requestCtx, commit, {}, target);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob));
    folly::coro::blockingWait(commitJob.complete());
    ASSERT_OK(commitJob.result().lengthInfo);
    expected += data;
  };
  auto prepareRead = [&](BatchReadJob &batch, const std::vector<uint32_t> &capacities) {
    batch.setVerifyAllFragments();
    auto job = &batch.front();
    job->state().storageTarget = target.get();
    target->aioPrepareBatchRead(std::span(&job, 1));
    ASSERT_OK(job->state().preparedResult);
    const auto extents = job->state().chunkHolder.chunk()->read_extents();
    ASSERT_EQ(extents.size(), capacities.size());
    for (size_t i = 0; i < capacities.size(); ++i) {
      EXPECT_EQ(extents[i].length, capacities[i]);
    }
    job->state().localbuf = net::RDMABuf::allocate(chunkSize);
    ASSERT_TRUE(job->state().localbuf.valid());
  };
  auto completeRead = [&](BatchReadJob &batch, std::string_view content) {
    folly::coro::blockingWait(worker.enqueue(AioReadJobIterator(&batch)));
    folly::coro::blockingWait(batch.complete());
    ASSERT_OK(batch.front().result().lengthInfo);
    EXPECT_EQ(*batch.front().result().lengthInfo, content.size());
    EXPECT_EQ(batch.front().buffer(), content);
    EXPECT_EQ(batch.front().result().checksum, ChecksumInfo::create(ChecksumType::CRC32C, content));
  };
  ReadIO read;
  read.key.chunkId = chunkId;
  read.length = chunkSize;
  auto readCurrent = [&](const std::vector<uint32_t> &capacities) {
    IOResult result;
    BatchReadJob batch(read, nullptr, result, ChecksumType::CRC32C);
    ASSERT_NO_FATAL_FAILURE(prepareRead(batch, capacities));
    ASSERT_NO_FATAL_FAILURE(completeRead(batch, expected));
  };

  ASSERT_NO_FATAL_FAILURE(append(64_KB - 17));
  ASSERT_NO_FATAL_FAILURE(readCurrent({64_KB}));
  ASSERT_NO_FATAL_FAILURE(append(96_KB));
  ASSERT_NO_FATAL_FAILURE(readCurrent({64_KB, 64_KB}));

  ASSERT_OK(config.update(std::string_view{"[storage_target]\nenable_append_optimization = false"}, true));
  EXPECT_FALSE(config.storage_target().enable_append_optimization());
  // Disabling applies to new growth; existing extents remain readable and writable.
  ASSERT_NO_FATAL_FAILURE(readCurrent({64_KB, 64_KB}));
  ASSERT_NO_FATAL_FAILURE(append(128_KB - 7));
  ASSERT_NO_FATAL_FAILURE(readCurrent({64_KB, 64_KB}));

  IOResult retainedResult;
  BatchReadJob retainedRead(read, nullptr, retainedResult, ChecksumType::CRC32C);
  ASSERT_NO_FATAL_FAILURE(prepareRead(retainedRead, {64_KB, 64_KB}));
  const auto retainedContent = expected;
  ASSERT_NO_FATAL_FAILURE(append(192_KB - 5));
  ASSERT_NO_FATAL_FAILURE(readCurrent({256_KB}));

  ASSERT_OK(config.update(std::string_view{"[storage_target]\nenable_append_optimization = true"}, true));
  EXPECT_TRUE(config.storage_target().enable_append_optimization());
  ASSERT_NO_FATAL_FAILURE(append(256_KB + 19));
  ASSERT_NO_FATAL_FAILURE(readCurrent({256_KB, 256_KB}));
  // A read prepared before CoW still owns and reads the original two extents.
  ASSERT_NO_FATAL_FAILURE(completeRead(retainedRead, retainedContent));
}

TEST(TestChunkEngine, AppendExtentsBatchRead) {
  folly::test::TemporaryDirectory tmpPath;
  constexpr TargetId targetId{0};
  const ChunkId chunkId{1, 1};
  constexpr uint32_t chunkSize = 2_MB;

  StorageTargets::Config config;
  config.storage_target().set_enable_append_optimization(true);
  config.storage_target().set_use_64kib_extents(true);
  config.set_target_num_per_path(1);
  config.set_target_paths({tmpPath.path()});
  config.set_allow_disk_without_uuid(true);
  StorageTargets::CreateConfig createConfig;
  createConfig.set_allow_disk_without_uuid(true);
  createConfig.set_target_ids({targetId});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.create(createConfig));
  auto targetResult = targetMap.snapshot()->getTarget(targetId);
  ASSERT_OK(targetResult);
  auto target = (*targetResult)->storageTarget;

  UpdateWorker::Config updateConfig;
  UpdateWorker updateWorker(updateConfig);
  ASSERT_OK(updateWorker.start(1));
  ServiceRequestContext requestCtx;
  std::string expected;
  // Grow with unaligned writes, leaving a partially filled last checksum fragment.
  // Each committed version retains the old blocks.
  for (uint32_t end : {uint32_t{64_KB} - 17,
                       uint32_t{128_KB} - 13,
                       uint32_t{256_KB} - 11,
                       uint32_t{512_KB} - 7,
                       uint32_t{1_MB} - 5,
                       chunkSize - 3}) {
    std::string data(end - expected.size(), static_cast<char>('a' + expected.size() % 23));
    UpdateIO io;
    io.key.chunkId = chunkId;
    io.chunkSize = chunkSize;
    io.offset = expected.size();
    io.length = data.size();
    io.updateType = UpdateType::WRITE;
    io.checksum = ChecksumInfo::create(ChecksumType::CRC32C, data);
    CommitContext commit;
    UpdateJob update(requestCtx, io, commit, {}, target);
    update.state().data = reinterpret_cast<const uint8_t *>(data.data());
    folly::coro::blockingWait(updateWorker.enqueue(&update));
    folly::coro::blockingWait(update.complete());
    ASSERT_OK(update.result().lengthInfo);
    commit.commitIO.key = io.key;
    commit.commitIO.commitVer = update.result().updateVer;
    UpdateJob commitJob(requestCtx, commit, {}, target);
    folly::coro::blockingWait(updateWorker.enqueue(&commitJob));
    folly::coro::blockingWait(commitJob.complete());
    ASSERT_OK(commitJob.result().lengthInfo);
    expected += data;
  }

  auto readBatch = [&](AioReadWorker &worker, bool cachePopulate, bool failLastExtent) {
    std::vector<ReadIO> reads(5);
    reads[0].offset = 0;
    reads[0].length = chunkSize;
    reads[1].offset = 64_KB - 37;
    reads[1].length = 128_KB + 91;
    reads[2].offset = 1_MB + 123;
    reads[2].length = 1_MB;
    reads[3].offset = chunkSize - 83;
    reads[3].length = 200;
    reads[4].offset = chunkSize;
    reads[4].length = 200;
    std::vector<IOResult> results(reads.size());
    for (auto &read : reads) {
      read.key.chunkId = chunkId;
    }
    BatchReadJob batch(reads, results, ChecksumType::CRC32C);
    batch.setVerifyAllFragments();
    std::vector<AioReadJob *> jobs;
    for (AioReadJobIterator it(&batch); it;) {
      auto job = it++;
      job->state().storageTarget = target.get();
      jobs.push_back(job);
    }
    target->aioPrepareBatchRead(jobs);
    for (auto job : jobs) {
      ASSERT_OK(job->state().preparedResult);
      if (cachePopulate && job->state().dataLength != 0) {
        job->expandForCachePopulate();
      }
      job->state().localbuf = net::RDMABuf::allocate(chunkSize);
      ASSERT_TRUE(job->state().localbuf.valid());
    }
    const auto extents = jobs.front()->state().chunkHolder.chunk()->read_extents();
    ASSERT_EQ(extents.size(), chunkSize / kFragmentSize);
    for (const auto &extent : extents) {
      EXPECT_EQ(extent.length, kFragmentSize);
    }
    if (failLastExtent) {
      ASSERT_EQ(::ftruncate(extents.back().normal_fd, extents.back().offset), 0);
    }
    folly::coro::blockingWait(worker.enqueue(AioReadJobIterator(&batch)));
    folly::coro::blockingWait(batch.complete());
    for (size_t i = 0; i < jobs.size(); ++i) {
      auto &job = *jobs[i];
      SCOPED_TRACE(fmt::format("read {}, offset {}, length {}", i, reads[i].offset, reads[i].length));
      EXPECT_EQ(job.state().finishedReadSegments, job.state().readSegments.size());
      if (failLastExtent && (i == 0 || i == 2 || i == 3)) {
        ASSERT_ERROR(results[i].lengthInfo, StorageCode::kChunkReadFailed);
      } else {
        ASSERT_OK(results[i].lengthInfo);
        const auto offset = std::min<size_t>(reads[i].offset, expected.size());
        const auto length = std::min<size_t>(reads[i].length, expected.size() - offset);
        EXPECT_EQ(*results[i].lengthInfo, length);
        EXPECT_EQ(job.buffer(), std::string_view(expected).substr(offset, length));
        EXPECT_EQ(results[i].checksum,
                  ChecksumInfo::create(ChecksumType::CRC32C, std::string_view(expected).substr(offset, length)));
      }
    }
  };

  // A tiny ring must split a single logical read across multiple collect cycles.
  for (uint32_t maxEvents : {2u, 64u}) {
    AioReadWorker::Config aioConfig;
    aioConfig.set_num_threads(1);
    aioConfig.set_max_events(maxEvents);
    aioConfig.set_min_complete(maxEvents);
    AioReadWorker worker(aioConfig);
    ASSERT_OK(worker.start());
    for (bool buffered : {false, true}) {
      config.storage_target().set_use_buffer_io_for_read(buffered);
      readBatch(worker, false, false);
      readBatch(worker, true, false);
    }
    if (maxEvents == 64) {
      readBatch(worker, false, true);
    }
  }
}

}  // namespace
}  // namespace hf3fs::storage::test

namespace hf3fs::test {

struct AioStatusTestHelper {
  static void prepare(storage::IoUringStatus &status, storage::AioReadJob &job) {
    for (auto &segment : job.state().readSegments) {
      status.prepareSegment(segment);
    }
  }

  static int submitFirst(storage::IoUringStatus &status) {
    auto &sq = status.ring_.sq;
    const auto tail = sq.sqe_tail;
    sq.sqe_tail = sq.sqe_head + 1;
    const auto submitted = ::io_uring_submit(&status.ring_);
    sq.sqe_tail = tail;
    status.handleSubmitResult(submitted);
    return submitted;
  }

  static void failSubmit(storage::IoUringStatus &status, int error) { status.handleSubmitResult(error); }

  static void setRingSize(storage::IoUringStatus &status, uint32_t size) { status.maxEvents_ = size; }

  // Model a ring with one queued SQE and no kernel-accepted requests.
  static void queueUnsubmitted(storage::IoUringStatus &status, storage::AioReadJob::ReadSegment &segment) {
    status.submittingSegments_.push_back(&segment);
    ++status.inflight_;
  }
};

}  // namespace hf3fs::test

namespace hf3fs::storage::test {
namespace {

TEST(TestChunkEngine, AioSubmissionNoProgressIsBounded) {
  ReadIO read;
  IOResult result;
  BatchReadJob batch(read, nullptr, result, ChecksumType::NONE);
  auto &job = batch.front();
  job.state().readSegments.push_back(AioReadJob::ReadSegment{.job = &job});
  IoUringStatus status;
  using Helper = hf3fs::test::AioStatusTestHelper;
  Helper::queueUnsubmitted(status, job.state().readSegments.front());
  constexpr std::array noProgress{0, -EAGAIN, -EBUSY, -EINTR};
  Helper::failSubmit(status, -EAGAIN);
  ASSERT_EQ(status.inflight(), 1);
  for (unsigned i = 0; i < 16 && status.inflight(); ++i) {
    Helper::failSubmit(status, noProgress[i % noProgress.size()]);
  }
  ASSERT_EQ(status.inflight(), 0);
  ASSERT_EQ(job.state().finishedReadSegments, 1);
  ASSERT_ERROR(result.lengthInfo, StorageClientCode::kResourceBusy);
}

TEST(TestChunkEngine, AioSubmissionFailureRetainsSegmentsUntilDrained) {
  folly::test::TemporaryFile file;
  ASSERT_EQ(::ftruncate(file.fd(), 8192), 0);
  for (bool partial : {false, true}) {
    SCOPED_TRACE(partial);
    ReadIO read;
    read.length = 8192;
    IOResult result;
    BatchReadJob batch(read, nullptr, result, ChecksumType::NONE);
    auto &job = batch.front();
    job.state().dataLength = 8192;
    job.state().chunkLen = 8192;
    job.state().localbuf = net::RDMABuf::allocate(8192);
    ASSERT_TRUE(job.state().localbuf.valid());
    for (uint32_t offset : {0u, 4096u}) {
      job.state().readSegments.push_back(AioReadJob::ReadSegment{.job = &job,
                                                                 .fd = file.fd(),
                                                                 .offset = offset,
                                                                 .bufferOffset = offset,
                                                                 .length = 4096,
                                                                 .requiredLength = 4096});
    }
    IoUringStatus status;
    ASSERT_OK(status.init(4));
    hf3fs::test::AioStatusTestHelper::prepare(status, job);
    hf3fs::test::AioStatusTestHelper::failSubmit(status, -EAGAIN);
    EXPECT_EQ(status.inflight(), 2);
    EXPECT_EQ(job.state().finishedReadSegments, 0);
    if (partial) {
      ASSERT_EQ(hf3fs::test::AioStatusTestHelper::submitFirst(status), 1);
    }
    hf3fs::test::AioStatusTestHelper::failSubmit(status, -EINVAL);
    if (partial) {
      // The submitted CQE must be drained before either the queued SQE or the
      // owning job is released. The fake submit failure must not submit it later.
      EXPECT_EQ(job.state().finishedReadSegments, 0);
      while (status.inflight()) {
        status.reap(4);
      }
    }
    folly::coro::blockingWait(batch.complete());
    EXPECT_EQ(job.state().finishedReadSegments, 2);
    ASSERT_ERROR(result.lengthInfo, StorageClientCode::kResourceBusy);
    EXPECT_EQ(status.inflight(), 0);

    // First force ring setup to fail. The next valid setup must actually submit
    // its read (the bad fd then yields a real CQE instead of a stale setup error).
    for (auto ringSize : {std::numeric_limits<uint32_t>::max(), uint32_t{4}}) {
      SCOPED_TRACE(ringSize);
      hf3fs::test::AioStatusTestHelper::setRingSize(status, ringSize);
      ReadIO nextRead;
      nextRead.length = 4096;
      IOResult nextResult;
      BatchReadJob nextBatch(nextRead, nullptr, nextResult, ChecksumType::NONE);
      nextBatch.front().state().readSegments.push_back(
          AioReadJob::ReadSegment{.job = &nextBatch.front(), .fd = -1, .length = 4096, .requiredLength = 4096});
      nextBatch.front().state().chunkLen = 4096;
      nextBatch.front().state().localbuf = net::RDMABuf::allocate(4096);
      nextBatch.front().updateReadLength();
      status.setAioReadJobIterator(AioReadJobIterator(&nextBatch));
      status.collect();
      status.submit();
      while (status.inflight()) {
        status.reap(4);
      }
      folly::coro::blockingWait(nextBatch.complete());
      ASSERT_ERROR(nextResult.lengthInfo,
                   ringSize == 4 ? StorageCode::kChunkReadFailed : StorageClientCode::kResourceBusy);
      EXPECT_EQ(nextBatch.front().state().finishedReadSegments, 1);
    }
  }
}

}  // namespace
}  // namespace hf3fs::storage::test
