#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/synchronization/Baton.h>
#include <map>
#include <thread>
#include <vector>

#include "common/utils/Duration.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

TEST(TestDynamicCoroutinesPool, Normal) {
  DynamicCoroutinesPool::Config config;
  config.set_coroutines_num(8);
  DynamicCoroutinesPool pool(config);
  ASSERT_OK(pool.start());
  ASSERT_OK(pool.stopAndJoin());

  DynamicCoroutinesPool{config};
}

TEST(TestDynamicCoroutinesPool, ManyTasks) {
  constexpr auto N = 200;
  constexpr auto M = 64;
  DynamicCoroutinesPool::Config config;
  config.set_coroutines_num(M);
  DynamicCoroutinesPool pool(config);
  ASSERT_OK(pool.start());

  folly::coro::Baton baton;
  std::atomic<uint32_t> cnt{};
  std::atomic<uint32_t> current{};
  for (auto i = 0; i < N; ++i) {
    pool.enqueue(folly::coro::co_invoke([&]() -> CoTask<void> {
      auto now = ++current;
      CO_ASSERT_LE(now, M);
      co_await folly::coro::sleep(50_ms);
      if (++cnt == N) {
        baton.post();
      }
      --current;
    }));
  }

  folly::coro::blockingWait(baton);
}

TEST(TestDynamicCoroutinesPool, HotUpdated) {
  constexpr auto N = 64;
  DynamicCoroutinesPool::Config config;
  config.set_coroutines_num(1);
  DynamicCoroutinesPool pool(config);
  ASSERT_OK(pool.start());

  folly::coro::Baton baton;
  std::atomic<uint32_t> cnt{};
  std::atomic<uint32_t> current{};
  for (auto i = 0; i < N; ++i) {
    pool.enqueue(folly::coro::co_invoke([&]() -> CoTask<void> {
      auto now = ++current;
      config.set_coroutines_num(now + 1);
      config.update(toml::table{}, true);
      co_await folly::coro::sleep(50_ms);
      if (++cnt == N) {
        baton.post();
      }
      --current;
    }));
  }

  folly::coro::blockingWait(baton);
}

TEST(TestDynamicCoroutinesPool, ShardsShareThreadAndCoroutineBudgets) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(5);
  config.set_coroutines_num(6);
  DynamicCoroutinesPool pool(config, "sharded_pool", 2);
  ASSERT_OK(pool.start());

  folly::Baton<> started;
  folly::coro::Baton release;
  std::mutex mutex;
  std::map<folly::CPUThreadPoolExecutor *, size_t> coroutines;
  std::atomic<size_t> count{};
  std::atomic<bool> ranOnProducer{};
  const auto producer = std::this_thread::get_id();
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };
  for (auto i = 0; i < 6; ++i) {
    pool.enqueue(folly::coro::co_invoke([&]() -> CoTask<void> {
      auto *executor = co_await folly::coro::co_current_executor;
      auto *cpu = dynamic_cast<folly::CPUThreadPoolExecutor *>(executor);
      if (std::this_thread::get_id() == producer) {
        ranOnProducer = true;
      }
      {
        std::lock_guard lock(mutex);
        ++coroutines[cpu];
      }
      if (++count == 6) {
        started.post();
      }
      co_await release;
    }));
  }
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  EXPECT_FALSE(ranOnProducer);
  ASSERT_EQ(coroutines.size(), 2);
  size_t threads = 0;
  for (const auto &[executor, num] : coroutines) {
    ASSERT_NE(executor, nullptr);
    EXPECT_EQ(num, 3);
    threads += executor->numThreads();
  }
  EXPECT_EQ(threads, 5);

  ASSERT_OK(config.update(toml::parse("threads_num = 7"), true));
  threads = 0;
  for (const auto &[executor, num] : coroutines) {
    threads += executor->numThreads();
    EXPECT_GE(executor->numThreads(), 3);
  }
  EXPECT_EQ(threads, 7);
}

TEST(TestDynamicCoroutinesPool, ShardsPreserveQueueCapacityAndDrain) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(2);
  config.set_queue_size(2);
  DynamicCoroutinesPool pool(config, "sharded_queue", 2);
  ASSERT_OK(pool.start());
  folly::Baton<> started;
  folly::coro::Baton release;
  std::atomic<size_t> running{}, completed{};
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };
  auto work = [&]() -> CoTask<void> {
    if (++running == 2) {
      started.post();
    }
    co_await release;
    ++completed;
  };
  pool.enqueue(work());
  pool.enqueue(work());
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  EXPECT_TRUE(pool.tryEnqueue(work()));
  EXPECT_TRUE(pool.tryEnqueue(work()));
  EXPECT_FALSE(pool.tryEnqueue(work()));
  release.post();
  ASSERT_OK(pool.stopAndJoin());
  EXPECT_EQ(completed, 4);
}

TEST(TestDynamicCoroutinesPool, CoEnqueueWaitsForCapacityInsteadOfDropping) {
  constexpr auto N = 5;
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(2);
  config.set_queue_size(2);
  DynamicCoroutinesPool pool(config, "co_enqueue");
  ASSERT_OK(pool.start());

  folly::Baton<> bothRunning;
  folly::coro::Baton release;
  folly::Baton<> allCompleted;
  std::atomic<size_t> started{};
  std::atomic<size_t> completed{};
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  auto work = [&]() -> CoTask<void> {
    if (++started == 2) {
      bothRunning.post();
    }
    co_await release;
    if (++completed == N) {
      allCompleted.post();
    }
  };

  // Two coroutines take the first two tasks; the bounded queue takes the next two.
  pool.enqueue(work());
  pool.enqueue(work());
  ASSERT_TRUE(bothRunning.try_wait_for(std::chrono::seconds(10)));
  EXPECT_TRUE(pool.tryEnqueue(work()));
  EXPECT_TRUE(pool.tryEnqueue(work()));
  EXPECT_FALSE(pool.tryEnqueue(work()));

  // The queue is full: coEnqueue must block the producer until a slot frees up
  // instead of dropping the task like tryEnqueue() does.
  std::atomic<bool> enqueued{};
  std::thread producer([&] {
    folly::coro::blockingWait(pool.coEnqueue(work()));
    enqueued.store(true);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(enqueued.load());
  EXPECT_EQ(started.load(), 2u);

  release.post();
  producer.join();
  EXPECT_TRUE(enqueued.load());
  ASSERT_TRUE(allCompleted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(completed.load(), N);
}

TEST(TestDynamicCoroutinesPool, ShardedHotUpdatesKeepMakingProgress) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(4);
  config.set_coroutines_num(8);
  DynamicCoroutinesPool pool(config, "sharded_resize", 2);
  ASSERT_OK(pool.start());
  for (auto coros : {8, 1, 5, 2}) {
    ASSERT_OK(config.update(toml::parse(fmt::format("coroutines_num = {}\nthreads_num = {}", coros, coros + 2)), true));
    folly::Baton<> finished;
    std::atomic<size_t> count{};
    for (auto i = 0; i < 64; ++i) {
      pool.enqueue(folly::coro::co_invoke([&]() -> CoTask<void> {
        co_await folly::coro::sleep(1_ms);
        if (++count == 64) {
          finished.post();
        }
      }));
    }
    if (!finished.try_wait_for(std::chrono::seconds(10))) {
      pool.stopAndJoin();
      FAIL() << "sharded workers stopped making progress";
    }
    EXPECT_EQ(count, 64);
  }
  ASSERT_OK(pool.stopAndJoin());
}

TEST(TestDynamicCoroutinesPool, InvalidShardsAndRejectedThreadCount) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  EXPECT_THROW((DynamicCoroutinesPool{config, "invalid", 0}), StatusException);
  EXPECT_THROW((DynamicCoroutinesPool{config, "invalid", 3}), StatusException);
  DynamicCoroutinesPool pool(config, "invalid_resize", 2);
  ASSERT_OK(pool.start());
  config.set_threads_num(1);
  ASSERT_ERROR(pool.start(), StatusCode::kInvalidArg);
  ASSERT_OK(pool.stopAndJoin());
}

using KeyedEnqueueResult = DynamicCoroutinesPool::KeyedEnqueueResult;
using KeyedDiscardReason = DynamicCoroutinesPool::KeyedDiscardReason;

TEST(TestDynamicCoroutinesPool, KeyedQueueSkipsSaturatedUidAndPreservesItsFifo) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(2);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  config.set_queue_size(4);
  ASSERT_OK(qos.atomicallyUpdate(
      std::string_view{"[[rules]]\nuid_range = [0, 300001]\ncoroutine_ratio = 0.5\nqueue_ratio = 0.5"}));
  DynamicCoroutinesPool pool(config, "keyed_fairness");
  ASSERT_OK(pool.start());

  folly::Baton<> started, peerCompleted, backlogCompleted;
  folly::coro::Baton release;
  std::mutex mutex;
  std::vector<int> order;
  auto hold = [&]() -> CoTask<void> {
    started.post();
    co_await release;
  };
  auto backlog = [&](int value) -> CoTask<void> {
    std::lock_guard lock(mutex);
    order.push_back(value);
    if (order.size() == 2) backlogCompleted.post();
    co_return;
  };
  auto peer = [&]() -> CoTask<void> {
    peerCompleted.post();
    co_return;
  };
  auto enqueue = [&](uint32_t uid, CoTask<void> job) {
    return pool.tryEnqueueKeyed(std::move(job), {.uid = uid, .deadline = {}, .onDiscard = {}});
  };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(enqueue(300000, hold()), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(enqueue(300000, backlog(1)), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(300000, backlog(2)), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(300000, backlog(3)), KeyedEnqueueResult::kUidFull);
  ASSERT_EQ(enqueue(300001, peer()), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(peerCompleted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 2);

  release.post();
  ASSERT_TRUE(backlogCompleted.try_wait_for(std::chrono::seconds(10)));
  ASSERT_OK(pool.stopAndJoin());
  EXPECT_EQ(order, (std::vector<int>{1, 2}));
}

TEST(TestDynamicCoroutinesPool, KeyedQueueBoundsPendingCountsAndDiscardsOnStop) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  config.set_queue_size(4);
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\nqueue_ratio = 0.5"}));
  DynamicCoroutinesPool pool(config, "keyed_queue_limit");
  ASSERT_OK(pool.start());

  folly::Baton<> started;
  folly::coro::Baton release;
  std::atomic<uint32_t> stopped{}, ran{};
  std::atomic<bool> ownerStopped{};
  auto hold = [&]() -> CoTask<void> {
    started.post();
    co_await release;
  };
  auto work = [&]() -> CoTask<void> {
    ++ran;
    co_return;
  };
  auto discard = [&](KeyedDiscardReason reason) {
    EXPECT_EQ(reason, KeyedDiscardReason::kStopped);
    ++stopped;
  };
  auto enqueue = [&](uint32_t uid, CoTask<void> job, const std::atomic<bool> *owner = nullptr) {
    return pool.tryEnqueueKeyed(std::move(job),
                                {.uid = uid, .deadline = {}, .onDiscard = discard, .ownerStopped = owner});
  };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(enqueue(1, hold()), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(enqueue(1, work(), &ownerStopped), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(1, work(), &ownerStopped), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(1, work()), KeyedEnqueueResult::kUidFull);
  ASSERT_EQ(enqueue(2, work()), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(2, work()), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(3, work()), KeyedEnqueueResult::kPoolFull);
  EXPECT_EQ(pool.keyedPending(), 4);

  auto stopOwner = pool.makeKeyedOwnerStopper(ownerStopped);
  ownerStopped.store(true);
  stopOwner();
  EXPECT_EQ(pool.keyedPending(), 2);
  EXPECT_EQ(stopped, 2);
  EXPECT_EQ(enqueue(1, work(), &ownerStopped), KeyedEnqueueResult::kStopped);

  pool.stopKeyedAdmission();
  EXPECT_EQ(pool.keyedPending(), 0);
  EXPECT_EQ(enqueue(2, work()), KeyedEnqueueResult::kStopped);
  release.post();
  ASSERT_OK(pool.stopAndJoin());
  EXPECT_EQ(stopped, 4);
  EXPECT_EQ(ran, 0);
}

TEST(TestDynamicCoroutinesPool, KeyedQueueRunsUnkeyedWorkAfterClosingAdmission) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\nreserved_coroutine_ratio = 1.0"}));

  folly::Baton<> completed;
  auto work = [&]() -> CoTask<void> {
    completed.post();
    co_return;
  };
  DynamicCoroutinesPool pool(config, "keyed_close_unkeyed", 1, false, /*reserveUnkeyed=*/1);
  ASSERT_OK(pool.start());

  // The idle UID reserves the only execution slot until keyed admission closes.
  ASSERT_TRUE(pool.tryEnqueue(work()));
  EXPECT_FALSE(completed.ready());
  pool.stopKeyedAdmission();
  ASSERT_TRUE(completed.try_wait_for(std::chrono::seconds(10)));
  ASSERT_OK(pool.stopAndJoin());
}

TEST(TestDynamicCoroutinesPool, KeyedQueueExpiresWithoutWaitingForAWorker) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  config.set_queue_size(1);
  DynamicCoroutinesPool pool(config, "keyed_expiry");
  ASSERT_OK(pool.start());

  folly::Baton<> started, discarded, replacementCompleted;
  folly::coro::Baton release;
  std::atomic<bool> expiredRan{};
  auto hold = [&]() -> CoTask<void> {
    started.post();
    co_await release;
  };
  auto expired = [&]() -> CoTask<void> {
    expiredRan = true;
    co_return;
  };
  auto replacement = [&]() -> CoTask<void> {
    replacementCompleted.post();
    co_return;
  };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(pool.tryEnqueueKeyed(hold(), {.uid = 1, .deadline = {}, .onDiscard = {}}), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(pool.tryEnqueueKeyed(expired(),
                                 {.uid = 1,
                                  .deadline = RelativeTime::now() + 100_ms,
                                  .onDiscard =
                                      [&](KeyedDiscardReason reason) {
                                        EXPECT_EQ(reason, KeyedDiscardReason::kExpired);
                                        discarded.post();
                                      }}),
            KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(discarded.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 0);
  ASSERT_EQ(pool.tryEnqueueKeyed(replacement(), {.uid = 1, .deadline = {}, .onDiscard = {}}),
            KeyedEnqueueResult::kEnqueued);
  release.post();
  ASSERT_TRUE(replacementCompleted.try_wait_for(std::chrono::seconds(10)));
  ASSERT_OK(pool.stopAndJoin());
  EXPECT_FALSE(expiredRan);
}

TEST(TestDynamicCoroutinesPool, KeyedQueueRoundsDecimalPercentagesAtSlotBoundaries) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  config.set_queue_size(50);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\nqueue_ratio = 0.58"}));
  DynamicCoroutinesPool pool(config, "keyed_decimal_ratio");
  ASSERT_OK(pool.start());

  folly::coro::Baton release;
  auto hold = [&]() -> CoTask<void> { co_await release; };
  auto work = []() -> CoTask<void> { co_return; };
  auto enqueue = [&](CoTask<void> job) {
    return pool.tryEnqueueKeyed(std::move(job), {.uid = 1, .deadline = {}, .onDiscard = {}});
  };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(enqueue(hold()), KeyedEnqueueResult::kEnqueued);
  for (int i = 0; i < 29; ++i) {
    ASSERT_EQ(enqueue(work()), KeyedEnqueueResult::kEnqueued);
  }
  EXPECT_EQ(enqueue(work()), KeyedEnqueueResult::kUidFull);
}

TEST(TestDynamicCoroutinesPool, KeyedQueueReservesAnUnkeyedSlotAcrossResize) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(2);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  DynamicCoroutinesPool pool(config, "keyed_reserve", 1, false, /*reserveUnkeyed=*/1);
  ASSERT_OK(pool.start());

  folly::Baton<> started, unkeyedCompleted, queuedCompleted;
  folly::coro::Baton release;
  auto hold = [&]() -> CoTask<void> {
    started.post();
    co_await release;
  };
  auto complete = [](folly::Baton<> &baton) -> CoTask<void> {
    baton.post();
    co_return;
  };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(pool.tryEnqueueKeyed(hold(), {.uid = 1, .deadline = {}, .onDiscard = {}}), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(pool.tryEnqueueKeyed(complete(queuedCompleted), {.uid = 2, .deadline = {}, .onDiscard = {}}),
            KeyedEnqueueResult::kEnqueued);

  // UID 1 still occupies a keyed slot while the new rule reserves all keyed slots for UID 2.
  // The separate unkeyed slot remains available during this temporary overcommit.
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [2]\nreserved_coroutine_ratio = 1.0"}));
  ASSERT_TRUE(pool.tryEnqueue(complete(unkeyedCompleted)));
  ASSERT_TRUE(unkeyedCompleted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 1);

  ASSERT_OK(config.atomicallyUpdate(std::string_view{"coroutines_num = 3"}));
  ASSERT_TRUE(queuedCompleted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 0);
}

TEST(TestDynamicCoroutinesPool, UnmatchedUidCanUseTheWholePoolAndQueue) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(2);
  config.set_queue_size(2);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuid_range = [0, 300001]\ncoroutine_ratio = 0.25"}));
  DynamicCoroutinesPool pool(config, "keyed_default_capacity");
  ASSERT_OK(pool.start());

  folly::Baton<> bothStarted, bothCompleted;
  folly::coro::Baton release;
  std::atomic<uint32_t> started{}, completed{};
  auto hold = [&]() -> CoTask<void> {
    if (++started == 2) bothStarted.post();
    co_await release;
  };
  auto complete = [&]() -> CoTask<void> {
    if (++completed == 2) bothCompleted.post();
    co_return;
  };
  auto enqueue = [&](uint32_t uid, CoTask<void> job) {
    return pool.tryEnqueueKeyed(std::move(job), {.uid = uid, .deadline = {}, .onDiscard = {}});
  };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  // The last UID in the range gets floor(0.25 * 2) active slots. The end is exclusive.
  ASSERT_EQ(enqueue(300000, complete()), KeyedEnqueueResult::kUidFull);
  ASSERT_EQ(enqueue(300001, hold()), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(300001, hold()), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(bothStarted.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(enqueue(300001, complete()), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(300001, complete()), KeyedEnqueueResult::kEnqueued);
  EXPECT_EQ(pool.keyedPending(), 2);
  EXPECT_EQ(enqueue(300002, complete()), KeyedEnqueueResult::kPoolFull);
  release.post();
  ASSERT_TRUE(bothCompleted.try_wait_for(std::chrono::seconds(10)));
}

TEST(TestDynamicCoroutinesPool, UidReservationProtectsIdleHeadroomUnderBacklog) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(4);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [300001]\nreserved_coroutine_ratio = 0.25"}));
  DynamicCoroutinesPool pool(config, "keyed_uid_reservation");
  ASSERT_OK(pool.start());

  folly::Baton<> noisyStarted, noisyCompleted, reservedCompleted;
  folly::coro::Baton release;
  std::atomic<uint32_t> started{};
  auto hold = [&]() -> CoTask<void> {
    if (++started == 3) noisyStarted.post();
    co_await release;
  };
  auto complete = [](folly::Baton<> &baton) -> CoTask<void> {
    baton.post();
    co_return;
  };
  auto enqueue = [&](uint32_t uid, CoTask<void> job) {
    return pool.tryEnqueueKeyed(std::move(job), {.uid = uid, .deadline = {}, .onDiscard = {}});
  };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(enqueue(300000, hold()), KeyedEnqueueResult::kEnqueued);
  }
  ASSERT_TRUE(noisyStarted.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(enqueue(300000, complete(noisyCompleted)), KeyedEnqueueResult::kEnqueued);
  EXPECT_EQ(pool.keyedPending(), 1);

  // Each of the two UIDs would reserve 75%, so the previous policy stays in force.
  ASSERT_ERROR(qos.atomicallyUpdate(
                   std::string_view{"[[rules]]\nuid_range = [300001, 300003]\nreserved_coroutine_ratio = 0.75"}),
               StatusCode::kConfigValidateFailed);
  ASSERT_EQ(enqueue(300001, complete(reservedCompleted)), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(reservedCompleted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 1);

  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"rules = []"}));
  ASSERT_TRUE(noisyCompleted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 0);
}

TEST(TestDynamicCoroutinesPool, KeyedQueueReloadsWholeMatchingUidRules) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(4);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  config.set_queue_size(2);
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{R"(
    [[rules]]
    uid_range = [40, 43]
    coroutine_ratio = 0.75
    queue_ratio = 0.5

    [[rules]]
    uids = [41]
    coroutine_ratio = 0.25
  )"}));
  DynamicCoroutinesPool pool(config, "keyed_reload");
  ASSERT_OK(pool.start());

  folly::Baton<> firstStarted, secondStarted, thirdCompleted;
  folly::coro::Baton releaseFirst, releaseSecond;
  auto hold = [](folly::Baton<> &started, folly::coro::Baton &release) -> CoTask<void> {
    started.post();
    co_await release;
  };
  auto complete = [&]() -> CoTask<void> {
    thirdCompleted.post();
    co_return;
  };
  auto enqueue = [&](CoTask<void> job) {
    return pool.tryEnqueueKeyed(std::move(job), {.uid = 41, .deadline = {}, .onDiscard = {}});
  };
  SCOPE_EXIT {
    releaseFirst.post();
    releaseSecond.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(enqueue(hold(firstStarted, releaseFirst)), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(firstStarted.try_wait_for(std::chrono::seconds(10)));
  // The later rule's single active slot applies. Its omitted pending fields use pool defaults.
  ASSERT_EQ(enqueue(hold(secondStarted, releaseSecond)), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueue(complete()), KeyedEnqueueResult::kEnqueued);
  EXPECT_EQ(pool.keyedPending(), 2);
  ASSERT_ERROR(qos.atomicallyUpdate(std::string_view{R"(
    [[rules]]
    uid_range = [40, 42]
    uids = [41]
    coroutine_ratio = 0.0
  )"}),
               StatusCode::kConfigValidateFailed);
  EXPECT_EQ(enqueue(complete()), KeyedEnqueueResult::kUidFull);
  EXPECT_EQ(pool.keyedPending(), 2);

  ASSERT_OK(qos.atomicallyUpdate(std::string_view{R"(
    [[rules]]
    uids = [41]
    coroutine_ratio = 0.25

    [[rules]]
    uid_range = [41, 43]
    coroutine_ratio = 0.5
    queue_ratio = 0.0
  )"}));
  ASSERT_TRUE(secondStarted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 1);
  EXPECT_EQ(enqueue(complete()), KeyedEnqueueResult::kUidFull);
  releaseSecond.post();
  ASSERT_TRUE(thirdCompleted.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 0);
}

TEST(TestDynamicCoroutinesPool, KeyedQueueDiscardsDisabledUidBacklogOnReload) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  config.set_queue_size(3);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  DynamicCoroutinesPool pool(config, "keyed_reload_disabled_uid");
  ASSERT_OK(pool.start());

  folly::Baton<> started, discarded, peersCompleted;
  folly::coro::Baton release;
  std::atomic<uint32_t> disabledRuns{}, discardedCount{}, peerRuns{};
  auto hold = [&]() -> CoTask<void> {
    started.post();
    co_await release;
  };
  auto disabled = [&]() -> CoTask<void> {
    ++disabledRuns;
    co_return;
  };
  auto peer = [&]() -> CoTask<void> {
    if (++peerRuns == 3) peersCompleted.post();
    co_return;
  };
  auto discard = [&](KeyedDiscardReason reason) {
    EXPECT_EQ(reason, KeyedDiscardReason::kUidFull);
    if (++discardedCount == 2) discarded.post();
  };
  auto enqueuePeer = [&] { return pool.tryEnqueueKeyed(peer(), {.uid = 2, .deadline = {}, .onDiscard = {}}); };
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(pool.tryEnqueueKeyed(hold(), {.uid = 1, .deadline = {}, .onDiscard = {}}), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(pool.tryEnqueueKeyed(disabled(), {.uid = 1, .deadline = {}, .onDiscard = discard}),
              KeyedEnqueueResult::kEnqueued);
  }
  ASSERT_EQ(enqueuePeer(), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueuePeer(), KeyedEnqueueResult::kPoolFull);

  // The rule rounds UID 1's limit to zero with one worker. The running request keeps its slot.
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{"[[rules]]\nuids = [1]\ncoroutine_ratio = 0.5"}));
  ASSERT_TRUE(discarded.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 1);
  EXPECT_EQ(pool.tryEnqueueKeyed(disabled(), {.uid = 1, .deadline = {}, .onDiscard = {}}),
            KeyedEnqueueResult::kUidFull);
  ASSERT_EQ(enqueuePeer(), KeyedEnqueueResult::kEnqueued);
  ASSERT_EQ(enqueuePeer(), KeyedEnqueueResult::kEnqueued);
  EXPECT_EQ(peerRuns, 0);

  release.post();
  ASSERT_TRUE(peersCompleted.try_wait_for(std::chrono::seconds(10)));
  ASSERT_OK(pool.stopAndJoin());
  EXPECT_EQ(disabledRuns, 0);
  EXPECT_EQ(discardedCount, 2);
}

TEST(TestDynamicCoroutinesPool, KeyedQueueUsesNewCapacityWhenReloadingUidRules) {
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(1);
  config.set_coroutines_num(1);
  config.uid_qos().set_enabled(true);

  folly::Baton<> started, discarded;
  folly::coro::Baton release;
  auto hold = [&]() -> CoTask<void> {
    started.post();
    co_await release;
  };
  auto queued = []() -> CoTask<void> { co_return; };
  DynamicCoroutinesPool pool(config, "keyed_reload_resize");
  ASSERT_OK(pool.start());
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };

  ASSERT_EQ(pool.tryEnqueueKeyed(hold(), {.uid = 1, .deadline = {}, .onDiscard = {}}), KeyedEnqueueResult::kEnqueued);
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(pool.tryEnqueueKeyed(queued(),
                                 {.uid = 1,
                                  .deadline = RelativeTime::now() + 1_min,
                                  .onDiscard =
                                      [&](KeyedDiscardReason reason) {
                                        EXPECT_EQ(reason, KeyedDiscardReason::kUidFull);
                                        discarded.post();
                                      }}),
            KeyedEnqueueResult::kEnqueued);

  // The new ratio rounds to one slot with the new size, so the pending request stays queued.
  ASSERT_OK(config.atomicallyUpdate(
      std::string_view{"coroutines_num = 2\n[[uid_qos.rules]]\nuids = [1]\ncoroutine_ratio = 0.5"}));
  EXPECT_EQ(pool.keyedPending(), 1);

  // Shrinking on its own can disable the UID under the same rule.
  ASSERT_OK(config.atomicallyUpdate(std::string_view{"coroutines_num = 1"}));
  ASSERT_TRUE(discarded.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(pool.keyedPending(), 0);
}

TEST(TestDynamicCoroutinesPool, KeyedQueueKeepsLimitsUnderConcurrentLoad) {
  constexpr uint32_t kCapacity = 8, kProducers = 4, kJobsPerProducer = 5000, kUids = 16;
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(4);
  config.set_coroutines_num(kCapacity);
  config.set_queue_size(64);
  auto &qos = config.uid_qos();
  qos.set_enabled(true);
  // UID 0 can run two requests at a time. UID 1 keeps two slots that others cannot borrow.
  ASSERT_OK(qos.atomicallyUpdate(std::string_view{R"(
    [[rules]]
    uids = [0]
    coroutine_ratio = 0.25

    [[rules]]
    uids = [1]
    reserved_coroutine_ratio = 0.25
  )"}));
  DynamicCoroutinesPool pool(config, "keyed_concurrent");
  ASSERT_OK(pool.start());

  std::atomic<uint32_t> active{}, limited{}, others{}, violations{};
  std::atomic<uint64_t> accepted{}, ran{}, discarded{};
  SCOPE_EXIT { pool.stopAndJoin(); };
  auto work = [&](std::optional<uint32_t> uid) -> CoTask<void> {
    const bool reservedOwner = uid == 1u;
    if (++active > kCapacity) ++violations;
    if (uid == 0u && ++limited > 2) ++violations;
    if (!reservedOwner && ++others > kCapacity - 2) ++violations;
    co_await folly::coro::co_reschedule_on_current_executor;
    if (!reservedOwner) --others;
    if (uid == 0u) --limited;
    --active;
    ++ran;
  };
  auto discard = [&](KeyedDiscardReason reason) {
    if (reason != KeyedDiscardReason::kExpired) {
      ++violations;
    }
    ++discarded;
  };

  std::vector<std::thread> producers;
  for (uint32_t producer = 0; producer < kProducers; ++producer) {
    producers.emplace_back([&, producer] {
      for (uint32_t i = 0; i < kJobsPerProducer; ++i) {
        const uint32_t uid = (i + producer) % kUids;
        while (true) {
          bool enqueued;
          if (i % 7 == 0) {
            enqueued = pool.tryEnqueue(work(std::nullopt));
          } else {
            // Some requests expire while they wait behind their UID's earlier requests.
            auto deadline = i % 5 == 0 ? std::optional(RelativeTime::now() + 200_us) : std::nullopt;
            enqueued = pool.tryEnqueueKeyed(work(uid), {.uid = uid, .deadline = deadline, .onDiscard = discard}) ==
                       KeyedEnqueueResult::kEnqueued;
          }
          if (enqueued) {
            ++accepted;
            break;
          }
          std::this_thread::yield();
        }
      }
    });
  }
  for (auto &producer : producers) {
    producer.join();
  }
  EXPECT_EQ(accepted, kProducers * kJobsPerProducer);
  const auto waitUntil = RelativeTime::now() + 10_s;
  while (ran + discarded < accepted && RelativeTime::now() < waitUntil) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(ran + discarded, accepted);
  EXPECT_EQ(pool.keyedPending(), 0);
  ASSERT_OK(pool.stopAndJoin());
  EXPECT_EQ(violations, 0);
}

}  // namespace
}  // namespace hf3fs::test
