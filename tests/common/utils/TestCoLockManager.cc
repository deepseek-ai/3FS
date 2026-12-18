#include <array>
#include <atomic>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/coro/Timeout.h>
#include <gtest/gtest.h>
#include <optional>

#include "common/utils/CoLockManager.h"
#include "common/utils/Duration.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

using namespace std::chrono_literals;

TEST(TestCoLockManager, Normal) {
  CoLockManager lockManager;
  {
    folly::coro::Baton baton;
    auto guard = lockManager.lock(baton, "A", "no wait");
    folly::coro::blockingWait(guard.lock());
  }
  {
    folly::coro::Baton baton;
    auto guard = lockManager.lock(baton, "A", "no wait");
    folly::coro::blockingWait(guard.lock());
  }

  folly::CPUThreadPoolExecutor executor(1);
  folly::coro::co_invoke([&]() -> CoTask<void> {
    folly::coro::Baton baton;
    auto guard = lockManager.lock(baton, "B", "first");
    CO_ASSERT_TRUE(guard.locked());
    co_await guard.lock();
    co_await folly::coro::sleep(200ms);
    co_return;
  })
      .scheduleOn(&executor)
      .start();

  folly::coro::co_invoke([&]() -> CoTask<void> {
    co_await folly::coro::sleep(100ms);
    folly::coro::Baton baton;
    auto start = RelativeTime::now();
    auto guard = lockManager.lock(baton, "B", "second");
    CO_ASSERT_FALSE(guard.locked());
    co_await guard.lock();
    auto elapsed = RelativeTime::now() - start;
    CO_ASSERT_TRUE(70_ms <= elapsed);
    CO_ASSERT_TRUE(elapsed <= 130_ms);
    co_await folly::coro::sleep(200ms);
    co_return;
  })
      .scheduleOn(&executor)
      .start();

  {
    std::this_thread::sleep_for(300ms);
    folly::coro::Baton baton;
    auto start = RelativeTime::now();
    auto guard = lockManager.lock(baton, "B", "third");
    ASSERT_FALSE(guard.locked());
    folly::coro::blockingWait(guard.lock());
    auto elapsed = RelativeTime::now() - start;
    ASSERT_NEAR(elapsed.asMs().count(), 100, 30);
  }
}

TEST(TestCoLockManager, Concurrent) {
  CoLockManager lockManager;
  folly::CPUThreadPoolExecutor executor(16);
  constexpr auto N = 20000;
  auto cnt = 0;
  auto current = 0;
  folly::coro::Baton finish;
  for (auto i = 0; i < N; ++i) {
    folly::coro::co_invoke([&]() -> CoTask<void> {
      folly::coro::Baton baton;
      auto guard = lockManager.lock(baton, "A");
      co_await guard.lock();
      ++current;
      CO_ASSERT_EQ(current, 1);
      if (++cnt == N) {
        finish.post();
      }
      --current;
    })
        .scheduleOn(&executor)
        .start();
  }
  auto result = folly::coro::blockingWait(
      folly::coro::co_awaitTry(folly::coro::timeout([&]() -> CoTask<void> { co_await finish; }(), 5s)));
  ASSERT_FALSE(result.hasException());
}

TEST(TestCoLockManager, Concurrent2) {
  CoLockManager lockManager;
  constexpr auto N = 20000;
  auto cnt = 0;
  auto current = 0;
  folly::coro::Baton finish;
  std::vector<std::thread> threads(16);
  for (auto &thread : threads) {
    thread = std::thread([&] {
      for (auto i = 0; i < N / 16; ++i) {
        folly::coro::Baton baton;
        auto guard = lockManager.lock(baton, "A");
        if (!guard.locked()) {
          folly::coro::blockingWait(guard.lock());
        }
        ++current;
        ASSERT_EQ(current, 1);
        if (++cnt == N) {
          finish.post();
        }
        --current;
      }
    });
  }
  auto result = folly::coro::blockingWait(
      folly::coro::co_awaitTry(folly::coro::timeout([&]() -> CoTask<void> { co_await finish; }(), 5s)));
  ASSERT_FALSE(result.hasException());
  for (auto &thread : threads) {
    thread.join();
  }
}

TEST(TestCoLockManager, Concurrent3) {
  CoLockManager lockManager;
  constexpr auto N = 20000;
  auto cnt = 0;
  auto current = 0;
  folly::coro::Baton finish;
  std::vector<std::thread> threads(16);
  for (auto &thread : threads) {
    thread = std::thread([&] {
      for (auto i = 0; i < N / 16;) {
        folly::coro::Baton baton;
        auto guard = lockManager.tryLock(baton, "A");
        if (!guard.locked()) {
          continue;
        }

        ++current;
        ASSERT_EQ(current, 1);
        if (++cnt == N) {
          finish.post();
        }
        --current;
        ++i;
      }
    });
  }
  auto result = folly::coro::blockingWait(
      folly::coro::co_awaitTry(folly::coro::timeout([&]() -> CoTask<void> { co_await finish; }(), 5s)));
  ASSERT_FALSE(result.hasException());
  for (auto &thread : threads) {
    thread.join();
  }
}

TEST(TestCoLockManager, SharedOwnersAndTryLockFairness) {
  CoLockManager lockManager;
  std::array<folly::coro::Baton, 7> batons;
  std::optional<CoLockManager<>::Guard> firstReader(lockManager.lockShared(batons[0], "A", "first reader"));
  std::optional<CoLockManager<>::Guard> secondReader(lockManager.tryLockShared(batons[1], "A"));
  EXPECT_TRUE(firstReader->locked());
  EXPECT_TRUE(secondReader->locked());
  EXPECT_FALSE(lockManager.tryLock(batons[2], "A").locked());

  std::optional<CoLockManager<>::Guard> writer(lockManager.lock(batons[3], "A", "writer"));
  EXPECT_FALSE(writer->locked());
  EXPECT_EQ(writer->currentTag(), "first reader");
  // A queued writer prevents new readers from bypassing it, including non-blocking attempts.
  EXPECT_FALSE(lockManager.tryLockShared(batons[4], "A").locked());
  std::optional<CoLockManager<>::Guard> laterReader(lockManager.lockShared(batons[5], "A"));
  EXPECT_FALSE(laterReader->locked());
  auto otherChunk = lockManager.lock(batons[6], "B");
  EXPECT_TRUE(otherChunk.locked());

  // Shared owners may release in either order; the writer needs both to finish.
  secondReader.reset();
  EXPECT_FALSE(writer->locked());
  firstReader.reset();
  EXPECT_TRUE(writer->locked());
  EXPECT_FALSE(laterReader->locked());
  writer.reset();
  EXPECT_TRUE(laterReader->locked());
}

TEST(TestCoLockManager, FairReaderWriterBatches) {
  CoLockManager lockManager;
  std::array<folly::coro::Baton, 8> batons;
  std::array<std::optional<CoLockManager<>::Guard>, 8> guards;
  constexpr std::array shared{false, true, true, false, true, false, true, true};
  for (std::size_t i = 0; i < guards.size(); ++i) {
    guards[i].emplace(shared[i] ? lockManager.lockShared(batons[i], "A") : lockManager.lock(batons[i], "A"));
    EXPECT_EQ(guards[i]->locked(), i == 0);
  }

  guards[0].reset();
  EXPECT_TRUE(guards[1]->locked());
  EXPECT_TRUE(guards[2]->locked());
  for (std::size_t i = 3; i < guards.size(); ++i) {
    EXPECT_FALSE(guards[i]->locked());
  }
  guards[2].reset();
  EXPECT_FALSE(guards[3]->locked());
  guards[1].reset();
  EXPECT_TRUE(guards[3]->locked());
  EXPECT_FALSE(guards[4]->locked());
  guards[3].reset();
  EXPECT_TRUE(guards[4]->locked());
  EXPECT_FALSE(guards[5]->locked());
  guards[4].reset();
  EXPECT_TRUE(guards[5]->locked());
  EXPECT_FALSE(guards[6]->locked());
  EXPECT_FALSE(guards[7]->locked());
  guards[5].reset();
  EXPECT_TRUE(guards[6]->locked());
  EXPECT_TRUE(guards[7]->locked());
}

TEST(TestCoLockManager, SharedExclusiveConcurrent) {
  CoLockManager lockManager;
  std::atomic<int> readers = 0;
  std::atomic<int> writers = 0;
  constexpr int numThreads = 16;
  folly::coro::Baton start;
  std::vector<std::thread> threads;
  for (int thread = 0; thread < numThreads; ++thread) {
    threads.emplace_back([&, thread] {
      folly::coro::blockingWait(folly::coro::co_invoke([&]() -> CoTask<void> { co_await start; }));
      for (int iteration = 0; iteration < 1000; ++iteration) {
        folly::coro::Baton baton;
        const bool shared = (iteration + thread) % 4 != 0;
        auto guard = shared ? lockManager.lockShared(baton, "A") : lockManager.lock(baton, "A");
        folly::coro::blockingWait(guard.lock());
        if (shared) {
          ++readers;
          EXPECT_EQ(writers.load(), 0);
          std::this_thread::yield();
          EXPECT_EQ(writers.load(), 0);
          --readers;
        } else {
          EXPECT_EQ(writers.fetch_add(1), 0);
          EXPECT_EQ(readers.load(), 0);
          std::this_thread::yield();
          EXPECT_EQ(readers.load(), 0);
          --writers;
        }
      }
    });
  }
  start.post();
  for (auto &thread : threads) {
    thread.join();
  }
}

TEST(TestCoLockManager, SharedRehashWhileGuardsAlive) {
  CoLockManager<1> lockManager;
  std::array<folly::coro::Baton, 3> batons;
  std::optional<CoLockManager<1>::Guard> first(lockManager.lockShared(batons[0], "first"));
  std::optional<CoLockManager<1>::Guard> second(lockManager.lockShared(batons[1], "first"));
  std::optional<CoLockManager<1>::Guard> writer(lockManager.lock(batons[2], "first"));
  constexpr std::size_t numKeys = 10000;
  auto otherBatons = std::make_unique<folly::coro::Baton[]>(numKeys);
  std::vector<CoLockManager<1>::Guard> otherGuards;
  otherGuards.reserve(numKeys);
  for (std::size_t i = 0; i < numKeys; ++i) {
    otherGuards.push_back(lockManager.lock(otherBatons[i], "key-" + std::to_string(i)));
    EXPECT_TRUE(otherGuards.back().locked());
  }
  first.reset();
  EXPECT_FALSE(writer->locked());
  second.reset();
  EXPECT_TRUE(writer->locked());
}

TEST(TestCoLockManager, RehashWhileGuardAlive) {
  CoLockManager<1> lockManager;
  folly::coro::Baton firstBaton;
  auto firstGuard = lockManager.lock(firstBaton, "first");
  ASSERT_TRUE(firstGuard.locked());

  for (auto i = 0; i < 10000; ++i) {
    folly::coro::Baton baton;
    auto guard = lockManager.lock(baton, "key-" + std::to_string(i));
    ASSERT_TRUE(guard.locked());
  }
}

}  // namespace
}  // namespace hf3fs::test
