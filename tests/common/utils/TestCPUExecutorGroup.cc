#include <array>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/Task.h>
#include <folly/synchronization/Baton.h>
#include <folly/synchronization/Latch.h>
#include <gtest/gtest.h>
#include <thread>

#include "common/utils/CPUExecutorGroup.h"

namespace hf3fs::test {
namespace {
using Strategy = CPUExecutorGroup::ExecutorStrategy;

TEST(TestCPUExecutorGroup, ShardsPreserveThreadBudgetAndStrategy) {
  for (auto strategy : {Strategy::SHARED_QUEUE,
                        Strategy::SHARED_QUEUE_THROTTLED,
                        Strategy::SHARED_NOTHING,
                        Strategy::WORK_STEALING,
                        Strategy::ROUND_ROBIN,
                        Strategy::GROUP_WAITING_4,
                        Strategy::GROUP_WAITING_8,
                        Strategy::SHARED_NOTHING_LIFO_THROTTLED,
                        Strategy::GROUP_4_LIFO_THROTTLED,
                        Strategy::GROUP_8_LIFO_THROTTLED}) {
    auto groupSize = (strategy == Strategy::GROUP_WAITING_4 || strategy == Strategy::GROUP_4_LIFO_THROTTLED)   ? 4
                     : (strategy == Strategy::GROUP_WAITING_8 || strategy == Strategy::GROUP_8_LIFO_THROTTLED) ? 8
                                                                                                               : 1;
    for (auto shards : {1u, 2u, 3u}) {
      SCOPED_TRACE(fmt::format("strategy {}, shards {}", static_cast<int>(strategy), shards));
      CPUExecutorGroup group(3 * groupSize, "test", strategy, nullptr, shards);
      EXPECT_EQ(group.getStrategy(), strategy);
      EXPECT_EQ(group.getPoolStats().threadCount, 3 * groupSize);
      auto sharedQueue = strategy == Strategy::SHARED_QUEUE || strategy == Strategy::SHARED_QUEUE_THROTTLED;
      EXPECT_EQ(group.size(), sharedQueue ? shards : 3);
      std::atomic<size_t> completed{};
      for (auto &executor : group.getAll()) {
        executor->add([&] { ++completed; });
      }
      group.join();
      EXPECT_EQ(completed, group.size());
    }
  }
}

TEST(TestCPUExecutorGroup, BlockedShardDoesNotBlockOtherShards) {
  for (auto strategy : {Strategy::SHARED_QUEUE, Strategy::SHARED_QUEUE_THROTTLED}) {
    CPUExecutorGroup group(5, "test", strategy, nullptr, 2);
    ASSERT_EQ(group.size(), 2);
    EXPECT_EQ(group.get(0).numThreads(), 3);
    EXPECT_EQ(group.get(1).numThreads(), 2);
    folly::Baton<> occupied, otherShard;
    folly::Latch release(1);
    auto unblock = [&] {
      if (!release.try_wait()) release.count_down();
    };
    std::atomic<size_t> started{};
    std::atomic<bool> pendingRan{};
    SCOPE_EXIT {
      unblock();
      group.join();
    };
    for (size_t i = 0; i < 3; ++i) {
      group.get(0).add([&] {
        if (++started == 3) occupied.post();
        release.wait();
      });
    }
    ASSERT_TRUE(occupied.try_wait_for(std::chrono::seconds(10)));
    group.get(0).add([&] { pendingRan = true; });
    group.get(1).add([&] { otherShard.post(); });
    ASSERT_TRUE(otherShard.try_wait_for(std::chrono::seconds(10)));
    EXPECT_FALSE(pendingRan);
    unblock();
    group.join();
    EXPECT_TRUE(pendingRan);
  }
}

folly::coro::Task<void> awaitExternalCompletion(folly::coro::Baton &baton,
                                                std::atomic<size_t> &started,
                                                folly::Baton<> &allStarted,
                                                size_t taskCount,
                                                std::atomic<size_t> &completed) {
  if (++started == taskCount) allStarted.post();
  co_await baton;
  ++completed;
}

TEST(TestCPUExecutorGroup, ThrottledStrategiesResumeAndDrainOnJoin) {
  for (auto strategy : {Strategy::SHARED_QUEUE_THROTTLED,
                        Strategy::SHARED_NOTHING_LIFO_THROTTLED,
                        Strategy::GROUP_4_LIFO_THROTTLED,
                        Strategy::GROUP_8_LIFO_THROTTLED}) {
    SCOPED_TRACE(magic_enum::enum_name(strategy));
    for (auto interval : {std::optional<Duration>{}, std::optional<Duration>{0_us}, std::optional<Duration>{20_us}}) {
      for (auto spin : {std::optional<Duration>{}, std::optional<Duration>{0_us}, std::optional<Duration>{5_us}}) {
        SCOPED_TRACE(spin ? spin->toString() : "default spin");
        SCOPED_TRACE(interval ? interval->toString() : "Folly default");
        std::atomic<size_t> completed{}, started{};
        folly::Baton<> allStarted;
        constexpr size_t kCompletionThreads = 16;
        constexpr size_t kTaskCount = 128;
        std::array<folly::coro::Baton, kCompletionThreads> batons;
        CPUExecutorGroup group(32, "throttled", strategy, nullptr, 2, false, interval, spin);
        SCOPE_EXIT {
          for (auto &baton : batons) baton.post();
          group.join();
        };
        for (size_t i = 0; i < kTaskCount; ++i) {
          awaitExternalCompletion(batons[i % kCompletionThreads], started, allStarted, kTaskCount, completed)
              .scheduleOn(&group.pickNext())
              .start([](folly::Try<void> &&result) { EXPECT_FALSE(result.hasException()); });
        }
        ASSERT_TRUE(allStarted.try_wait_for(std::chrono::seconds(10)));
        // join() must leave the executors alive while outstanding coroutine
        // KeepAlives can still schedule their continuation from an external thread.
        std::thread joining([&] { group.join(); });
        std::array<std::thread, kCompletionThreads> producers;
        for (size_t i = 0; i < producers.size(); ++i) {
          producers[i] = std::thread([&, i] { batons[i].post(); });
        }
        for (auto &producer : producers) producer.join();
        joining.join();
        EXPECT_EQ(completed, kTaskCount);
      }
    }
  }
}

TEST(TestCPUExecutorGroup, ThrottledStrategyConfigNames) {
  for (auto [name, strategy] : {std::pair{"SHARED_NOTHING_LIFO_THROTTLED", Strategy::SHARED_NOTHING_LIFO_THROTTLED},
                                std::pair{"GROUP_4_LIFO_THROTTLED", Strategy::GROUP_4_LIFO_THROTTLED},
                                std::pair{"GROUP_8_LIFO_THROTTLED", Strategy::GROUP_8_LIFO_THROTTLED}}) {
    CPUExecutorGroup::Config config;
    ASSERT_TRUE(config.update(toml::parse(fmt::format("threadCount = 16\nstrategy = '{}'", name)), false));
    EXPECT_EQ(config.strategy(), strategy);
    CPUExecutorGroup group("configured", config);
    EXPECT_EQ(group.getStrategy(), strategy);
    EXPECT_EQ(group.getPoolStats().threadCount, 16);
  }
}

TEST(TestCPUExecutorGroup, OptionalWakeUpIntervalConfig) {
  CPUExecutorGroup::Config config;
  EXPECT_FALSE(config.wakeUpInterval());
  EXPECT_FALSE(config.toToml().contains("wakeUpInterval"));
  for (auto value : {"0us", "20us"}) {
    ASSERT_TRUE(config.update(toml::parse(fmt::format("wakeUpInterval = '{}'", value)), false));
    EXPECT_EQ(config.wakeUpInterval(), *Duration::from(value));
    CPUExecutorGroup::Config restored;
    ASSERT_TRUE(restored.update(config.toToml(), false));
    EXPECT_EQ(restored.wakeUpInterval(), config.wakeUpInterval());
    ASSERT_TRUE(restored.set_strategy(Strategy::GROUP_4_LIFO_THROTTLED));
    CPUExecutorGroup group("configured", restored);
    folly::Baton<> ran;
    group.pickNext().add([&] { ran.post(); });
    group.join();
    EXPECT_TRUE(ran.ready());
  }
  EXPECT_FALSE(config.update(toml::parse("wakeUpInterval = '-1us'"), false));
  EXPECT_FALSE(config.set_wakeUpInterval(Duration{std::chrono::nanoseconds(-1)}));
  EXPECT_THROW((CPUExecutorGroup{4,
                                 "invalid",
                                 Strategy::GROUP_4_LIFO_THROTTLED,
                                 nullptr,
                                 1,
                                 false,
                                 Duration{std::chrono::nanoseconds(-1)}}),
               StatusException);
}

TEST(TestCPUExecutorGroup, OptionalSpinMaxConfig) {
  CPUExecutorGroup::Config config;
  EXPECT_FALSE(config.spinMax());
  EXPECT_FALSE(config.toToml().contains("spinMax"));
  for (auto value : {"0us", "5us"}) {
    ASSERT_TRUE(config.update(toml::parse(fmt::format("spinMax = '{}'", value)), false));
    EXPECT_EQ(config.spinMax(), *Duration::from(value));
    CPUExecutorGroup::Config restored;
    ASSERT_TRUE(restored.update(config.toToml(), false));
    EXPECT_EQ(restored.spinMax(), config.spinMax());
    ASSERT_TRUE(restored.set_strategy(Strategy::GROUP_4_LIFO_THROTTLED));
    CPUExecutorGroup group("configured", restored);
    folly::Baton<> ran;
    group.pickNext().add([&] { ran.post(); });
    group.join();
    EXPECT_TRUE(ran.ready());
  }
  EXPECT_FALSE(config.update(toml::parse("spinMax = '-1us'"), false));
  EXPECT_FALSE(config.set_spinMax(Duration{std::chrono::nanoseconds(-1)}));
  EXPECT_THROW((CPUExecutorGroup{4,
                                 "invalid",
                                 Strategy::GROUP_4_LIFO_THROTTLED,
                                 nullptr,
                                 1,
                                 false,
                                 std::nullopt,
                                 Duration{std::chrono::nanoseconds(-1)}}),
               StatusException);
}

TEST(TestCPUExecutorGroup, InvalidGroupSizeReportsStrategyAndThreadCount) {
  for (auto strategy : {Strategy::GROUP_WAITING_4,
                        Strategy::GROUP_4_LIFO_THROTTLED,
                        Strategy::GROUP_WAITING_8,
                        Strategy::GROUP_8_LIFO_THROTTLED}) {
    const auto groupSize =
        (strategy == Strategy::GROUP_WAITING_4 || strategy == Strategy::GROUP_4_LIFO_THROTTLED) ? 4 : 8;
    // Single-shard construction must reject the same invalid budget during
    // preflight, before creating any thread factories or executors.
    for (auto shards : {1u, 2u}) {
      auto valid = CPUExecutorGroup::validateShardCount(10, strategy, shards);
      ASSERT_FALSE(valid);
      EXPECT_EQ(valid.error().code(), StatusCode::kInvalidArg);
      EXPECT_EQ(valid.error().message(),
                fmt::format("{} requires threadCount (10) to be a multiple of {}",
                            magic_enum::enum_name(strategy),
                            groupSize));
    }
    try {
      CPUExecutorGroup group(10, "invalid", strategy);
      FAIL() << "expected invalid thread count to be rejected";
    } catch (const StatusException &error) {
      EXPECT_NE(std::string(error.what())
                    .find(fmt::format("{} requires threadCount (10) to be a multiple of {}",
                                      magic_enum::enum_name(strategy),
                                      groupSize)),
                std::string::npos);
    }
  }
}

TEST(TestCPUExecutorGroup, RejectsInvalidShards) {
  EXPECT_THROW((CPUExecutorGroup{4, "test", Strategy::SHARED_QUEUE, nullptr, 0}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{4, "test", Strategy::SHARED_QUEUE, nullptr, 5}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{0, "test", Strategy::SHARED_QUEUE, nullptr, 2}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{10, "test", Strategy::GROUP_WAITING_4, nullptr, 2}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{8, "test", Strategy::GROUP_WAITING_8, nullptr, 2}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{10, "test", Strategy::GROUP_4_LIFO_THROTTLED}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{10, "test", Strategy::GROUP_4_LIFO_THROTTLED, nullptr, 2}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{12, "test", Strategy::GROUP_8_LIFO_THROTTLED}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{8, "test", Strategy::GROUP_8_LIFO_THROTTLED, nullptr, 2}), StatusException);
  EXPECT_THROW((CPUExecutorGroup{2, "test", Strategy::SHARED_NOTHING_LIFO_THROTTLED, nullptr, 3}), StatusException);
}
}  // namespace
}  // namespace hf3fs::test
