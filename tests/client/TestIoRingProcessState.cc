#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <random>
#include <set>
#include <thread>

#include "fuse/IoRing.h"

namespace hf3fs::test {
namespace {
using fuse::IoRingProcessState;

TEST(TestIoRingProcessState, ReadOptionsRefreshWithoutLeakingOverrides) {
  IoRingProcessState state;
  storage::client::ReadOptions source;
  const auto *snapshot = &state.prepareReadOptions(source, true);
  EXPECT_TRUE(snapshot->allowReadUncommitted());
  { auto clear = state.clearOnExit(); }
  source.targetSelection().set_trafficZone(std::string(128, 'z'));
  source.retry().set_max_retry_time(7_ms);
  EXPECT_EQ(snapshot, &state.prepareReadOptions(source, false));
  EXPECT_FALSE(snapshot->allowReadUncommitted());
  EXPECT_EQ(snapshot->targetSelection().trafficZone(), std::string(128, 'z'));
  EXPECT_EQ(snapshot->retry().max_retry_time(), 7_ms);
  source.set_allowReadUncommitted(true);
  source.targetSelection().set_trafficZone("");
  EXPECT_TRUE(state.prepareReadOptions(source, false).allowReadUncommitted());
  EXPECT_TRUE(snapshot->targetSelection().trafficZone().empty());
}

TEST(TestIoRingProcessState, SuspendedReadOptionsSurviveOtherJobsAndMigration) {
  IoRingProcessState first, second;
  storage::client::ReadOptions source;
  source.targetSelection().set_trafficZone("initial");
  folly::ManualExecutor executor;
  folly::coro::Baton resumeFirst, resumeSecond;
  CancellationSource cancel;
  auto run = [&](IoRingProcessState &state, folly::coro::Baton &resume, bool override) -> CoTask<void> {
    auto clear = state.clearOnExit();
    const auto &options = state.prepareReadOptions(source, override);
    co_await resume;
    co_await folly::coro::co_safe_point;
    EXPECT_EQ(options.targetSelection().trafficZone(), "initial");
    EXPECT_EQ(options.allowReadUncommitted(), override);
  };
  auto a = run(first, resumeFirst, true).scheduleOn(&executor).start();
  auto b = folly::coro::co_withCancellation(cancel.getToken(), run(second, resumeSecond, false))
               .scheduleOn(&executor)
               .start();
  auto finish = folly::makeGuard([&] {
    resumeFirst.post();
    resumeSecond.post();
    executor.drain();
  });
  executor.drain();
  source.targetSelection().set_trafficZone("updated");
  cancel.requestCancellation();
  resumeSecond.post();
  executor.drain();
  ASSERT_TRUE(b.isReady());
  EXPECT_THROW(std::move(b).get(), OperationCancelled);
  EXPECT_EQ(second.prepareReadOptions(source, false).targetSelection().trafficZone(), "updated");
  resumeFirst.post();
  std::thread continuation([&] { executor.drain(); });
  continuation.join();
  ASSERT_TRUE(a.isReady());
  EXPECT_NO_THROW(std::move(a).get());
}

void populate(IoRingProcessState &state, size_t count) {
  state.res.assign(count, -EIO);
  state.inodes.resize(count);
  for (size_t i = 0; i < count; ++i) {
    state.bufs.emplace_back(makeError(StatusCode::kInvalidArg));
  }
  state.writeTickets.resize(count);
  state.readSamples.resize(count);
  state.readArgs.resize(count);
  state.slowReads.resize(count);
  state.inodeWithTimes.resize(count);
  state.piovArgsVec.resize(count);
  state.piovArgsRetry.resize(count);
  state.hasChunkNotFound.assign(count, true);
  for (size_t i = 0; i < count; ++i) {
    state.addDistinctIds(i, Uuid::from(i, 0));
  }
}

void expectEmpty(const IoRingProcessState &state) {
  EXPECT_TRUE(state.res.empty());
  EXPECT_TRUE(state.inodes.empty());
  EXPECT_TRUE(state.bufs.empty());
  EXPECT_TRUE(state.writeTickets.empty());
  EXPECT_TRUE(state.inodeWithTimes.empty());
  EXPECT_TRUE(state.piovArgsVec.empty());
  EXPECT_TRUE(state.piovArgsRetry.empty());
  EXPECT_TRUE(state.hasChunkNotFound.empty());
  EXPECT_TRUE(state.readSamples.empty());
  EXPECT_TRUE(state.readArgs.empty());
  EXPECT_TRUE(state.slowReads.empty());
  EXPECT_TRUE(state.distinctFiles.empty());
  EXPECT_TRUE(state.distinctBufs.empty());
}

TEST(TestIoRingProcessState, ReleasesReferencesOnSuccessAndException) {
  IoRingProcessState state;
  for (bool fail : {false, true}) {
    auto owner = std::make_shared<int>(0);
    std::weak_ptr<int> weak = owner;
    auto run = [&]() -> CoTask<void> {
      auto clear = state.clearOnExit();
      // Aliasing pointers exercise ownership without constructing a FUSE singleton or mapping an IOV.
      state.inodes.emplace_back(owner, nullptr);
      state.inodeWithTimes.emplace_back(owner, nullptr);
      state.bufs.emplace_back(lib::ShmBufForIO(std::shared_ptr<lib::ShmBuf>(owner, nullptr), 0));
      owner.reset();
      EXPECT_FALSE(weak.expired());
      if (fail) {
        throw OperationCancelled();
      }
      co_return;
    };
    if (fail) {
      EXPECT_THROW(folly::coro::blockingWait(run()), OperationCancelled);
    } else {
      folly::coro::blockingWait(run());
    }
    EXPECT_TRUE(weak.expired());
    expectEmpty(state);
  }
}

TEST(TestIoRingProcessState, ReusesCapacityWithoutLeakingPreviousBatchState) {
  IoRingProcessState state;
  const ssize_t *allocation = nullptr;
  for (size_t count : {40, 8, 40}) {
    {
      auto clear = state.clearOnExit();
      state.res.resize(count);
      state.writeTickets.resize(count);
      state.hasChunkNotFound.resize(count);
      for (size_t i = 0; i < count; ++i) {
        EXPECT_EQ(state.res[i], 0);
        EXPECT_FALSE(state.writeTickets[i]);
        EXPECT_FALSE(state.hasChunkNotFound[i]);
      }
      populate(state, count);
      if (allocation) {
        EXPECT_EQ(state.res.data(), allocation);
      }
      allocation = state.res.data();
    }
    expectEmpty(state);
    EXPECT_GE(state.res.capacity(), 40);
  }
}

TEST(TestIoRingProcessState, LargeBatchesDoNotRetainUnboundedCapacity) {
  IoRingProcessState state;
  {
    auto clear = state.clearOnExit();
    populate(state, IoRingProcessState::kMaxRetainedIos + 1);
  }
  expectEmpty(state);
  EXPECT_EQ(state.res.capacity(), 0);
  EXPECT_EQ(state.inodes.capacity(), 0);
  EXPECT_EQ(state.bufs.capacity(), 0);
  EXPECT_EQ(state.writeTickets.capacity(), 0);
  EXPECT_EQ(state.inodeWithTimes.capacity(), 0);
  EXPECT_EQ(state.piovArgsVec.capacity(), 0);
  EXPECT_EQ(state.piovArgsRetry.capacity(), 0);
  EXPECT_EQ(state.hasChunkNotFound.capacity(), 0);
  EXPECT_EQ(state.readSamples.capacity(), 0);
  EXPECT_EQ(state.readArgs.capacity(), 0);
  EXPECT_EQ(state.slowReads.capacity(), 0);
  EXPECT_LE(state.distinctFiles.bucket_count(), IoRingProcessState::kMaxRetainedIos);
  EXPECT_LE(state.distinctBufs.bucket_count(), IoRingProcessState::kMaxRetainedIos);
}

TEST(TestIoRingProcessState, DistinctCountsMatchSetsAcrossWorkloads) {
  IoRingProcessState state;
  std::mt19937_64 random(42);
  for (size_t count : {0, 1, 8, 9, 40, 256, 1024, 2048}) {
    for (size_t files : {1, 4, 8, 9, 32, 512}) {
      for (size_t bufs : {1, 4, 8, 9, 32, 512}) {
        auto clear = state.clearOnExit();
        std::set<uint64_t> expectedFiles;
        std::set<Uuid> expectedBufs;
        for (size_t i = 0; i < count; ++i) {
          auto file = random() % files;
          auto buf = Uuid::from(random() % bufs, random() % 3);
          state.addDistinctIds(file, buf);
          expectedFiles.insert(file);
          expectedBufs.insert(buf);
        }
        auto [fileCount, bufCount] = state.distinctCounts();
        EXPECT_EQ(fileCount, expectedFiles.size());
        EXPECT_EQ(bufCount, expectedBufs.size());
      }
    }
  }
}

TEST(TestIoRingProcessState, DistinctCountsIncludeLateIdsAndBothUuidHalves) {
  IoRingProcessState state;
  auto clear = state.clearOnExit();
  for (size_t i = 0; i < 1024; ++i) {
    state.addDistinctIds(i % 8, Uuid::from(0, i % 8));
  }
  EXPECT_EQ(state.distinctCounts(), (std::pair<size_t, size_t>{8, 8}));
  state.addDistinctIds(UINT64_MAX, Uuid::from(1, 0));
  EXPECT_EQ(state.distinctCounts(), (std::pair<size_t, size_t>{9, 9}));
  state.addDistinctIds(0, Uuid::zero());
  EXPECT_EQ(state.distinctCounts(), (std::pair<size_t, size_t>{9, 9}));
}

TEST(TestIoRingProcessState, RepeatedIdsAreCountedIndependently) {
  IoRingProcessState state;
  auto clear = state.clearOnExit();
  for (size_t i = 0; i < 2048; ++i) {
    state.addDistinctIds(42, Uuid::zero());
  }
  EXPECT_EQ(state.distinctFiles.size(), 1);
  EXPECT_EQ(state.distinctBufs.size(), 1);
  for (size_t i = 0; i < 64; ++i) {
    state.addDistinctIds(42, Uuid::from(i % 2, 0));
  }
  EXPECT_EQ(state.distinctFiles.size(), 1);
  EXPECT_GT(state.distinctBufs.size(), 1);
  EXPECT_EQ(state.distinctCounts(), (std::pair<size_t, size_t>{1, 2}));
  state.addDistinctIds(43, Uuid::from(1, 0));
  EXPECT_EQ(state.distinctCounts(), (std::pair<size_t, size_t>{2, 2}));
}

TEST(TestIoRingProcessState, WorkersKeepIndependentInFlightState) {
  IoRingProcessState first, second;
  folly::ManualExecutor executor;
  folly::coro::Baton resumeFirst, resumeSecond;
  CancellationSource cancel;
  auto run = [](IoRingProcessState &state, folly::coro::Baton &resume, size_t count) -> CoTask<void> {
    auto clear = state.clearOnExit();
    populate(state, count);
    co_await resume;
    co_await folly::coro::co_safe_point;
  };
  auto firstResult = run(first, resumeFirst, 40).scheduleOn(&executor).start();
  auto secondResult =
      folly::coro::co_withCancellation(cancel.getToken(), run(second, resumeSecond, 8)).scheduleOn(&executor).start();
  auto finish = folly::makeGuard([&] {
    resumeFirst.post();
    resumeSecond.post();
    executor.drain();
  });
  executor.drain();
  EXPECT_EQ(first.res.size(), 40);
  EXPECT_EQ(second.res.size(), 8);
  cancel.requestCancellation();
  resumeSecond.post();
  executor.drain();
  ASSERT_TRUE(secondResult.isReady());
  EXPECT_THROW(std::move(secondResult).get(), OperationCancelled);
  expectEmpty(second);
  EXPECT_EQ(first.res.size(), 40);
  resumeFirst.post();
  executor.drain();
  ASSERT_TRUE(firstResult.isReady());
  std::move(firstResult).get();
  expectEmpty(first);
}
}  // namespace
}  // namespace hf3fs::test
