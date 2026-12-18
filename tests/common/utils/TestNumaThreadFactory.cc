#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/synchronization/Baton.h>
#include <folly/synchronization/Latch.h>
#include <gtest/gtest.h>
#include <map>
#include <numa.h>
#include <numaif.h>
#include <set>

#include "common/net/ThreadPoolGroup.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/NumaThreadFactory.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {
using Mask = std::unique_ptr<bitmask, decltype(&numa_bitmask_free)>;

std::set<int> bits(const bitmask *mask) {
  std::set<int> result;
  for (unsigned long i = 0; i < mask->size; ++i) {
    if (numa_bitmask_isbitset(mask, i)) result.insert(i);
  }
  return result;
}

struct Policy {
  std::set<int> cpus;
  std::set<int> memory;
  int mode = -1;
  bool valid = false;
  bool operator==(const Policy &) const = default;
};

Policy policy() {
  Mask cpus(numa_allocate_cpumask(), numa_bitmask_free);
  Mask memory(numa_allocate_nodemask(), numa_bitmask_free);
  Policy result;
  result.valid = numa_sched_getaffinity(0, cpus.get()) >= 0 &&
                 get_mempolicy(&result.mode, memory->maskp, memory->size, nullptr, 0) == 0;
  result.cpus = bits(cpus.get());
  result.memory = bits(memory.get());
  return result;
}

std::vector<Policy> expectedBindings() {
  std::vector<Policy> result;
  if (numa_available() < 0) return result;
  auto inherited = policy();
  if (!inherited.valid) return result;
  Mask memory(numa_allocate_nodemask(), numa_bitmask_free);
  if (get_mempolicy(nullptr, memory->maskp, memory->size, nullptr, MPOL_F_MEMS_ALLOWED)) return result;
  for (int node = 0; node <= numa_max_node(); ++node) {
    if (!numa_bitmask_isbitset(memory.get(), node)) continue;
    Mask cpus(numa_allocate_cpumask(), numa_bitmask_free);
    if (numa_node_to_cpus(node, cpus.get())) continue;
    Policy expected;
    for (auto cpu : inherited.cpus) {
      if (numa_bitmask_isbitset(cpus.get(), cpu)) expected.cpus.insert(cpu);
    }
    if (expected.cpus.empty()) continue;
    expected.mode = MPOL_BIND;
    expected.memory = {node};
    expected.valid = true;
    result.push_back(expected);
  }
  // Some CI containers permit queries but deny setting a memory policy.
  bool canBind = false;
  std::thread probe([&] {
    if (result.empty()) return;
    numa_bitmask_clearall(memory.get());
    numa_bitmask_setbit(memory.get(), *result.front().memory.begin());
    canBind = set_mempolicy(MPOL_BIND, memory->maskp, memory->size) == 0;
  });
  probe.join();
  if (!canBind) result.clear();
  return result;
}

TEST(TestNumaThreadFactory, SingleShardPreservesInheritedPolicy) {
  if (numa_available() < 0) GTEST_SKIP() << "NUMA unavailable";
  auto inherited = policy();
  ASSERT_TRUE(inherited.valid) << "NUMA policy query failed";
  auto factories = createNumaThreadFactories("single", 1);
  auto thread = factories[0]->newThread([&] { EXPECT_EQ(policy(), inherited); });
  thread.join();
  EXPECT_EQ(policy(), inherited);
}

TEST(TestNumaThreadFactory, RoundRobinWithinAllowedCpusAndMemory) {
  auto expected = expectedBindings();
  if (expected.empty()) GTEST_SKIP() << "NUMA binding unavailable";
  auto inherited = policy();
  auto factories = createNumaThreadFactories("bound", expected.size() + 1);
  for (size_t i = 0; i < factories.size(); ++i) {
    auto thread = factories[i]->newThread([&] { EXPECT_EQ(policy(), expected[i % expected.size()]); });
    thread.join();
  }
  EXPECT_EQ(policy(), inherited);
}

TEST(TestNumaThreadFactory, ExecutorStrategiesKeepWorkersOnTheirShard) {
  auto expected = expectedBindings();
  if (expected.empty()) GTEST_SKIP() << "NUMA binding unavailable";
  using Strategy = CPUExecutorGroup::ExecutorStrategy;
  for (auto strategy : {Strategy::SHARED_QUEUE,
                        Strategy::SHARED_QUEUE_THROTTLED,
                        Strategy::WORK_STEALING,
                        Strategy::SHARED_NOTHING,
                        Strategy::ROUND_ROBIN,
                        Strategy::GROUP_WAITING_4,
                        Strategy::GROUP_WAITING_8,
                        Strategy::SHARED_NOTHING_LIFO_THROTTLED,
                        Strategy::GROUP_4_LIFO_THROTTLED,
                        Strategy::GROUP_8_LIFO_THROTTLED}) {
    SCOPED_TRACE(static_cast<int>(strategy));
    auto unit = (strategy == Strategy::GROUP_WAITING_4 || strategy == Strategy::GROUP_4_LIFO_THROTTLED)   ? 4u
                : (strategy == Strategy::GROUP_WAITING_8 || strategy == Strategy::GROUP_8_LIFO_THROTTLED) ? 8u
                                                                                                          : 1u;
    CPUExecutorGroup group(6 * unit, "bound", strategy, nullptr, 2, true);
    EXPECT_EQ(group.getPoolStats().threadCount, 6 * unit);
    auto shared = strategy == Strategy::SHARED_QUEUE || strategy == Strategy::SHARED_QUEUE_THROTTLED;
    for (size_t i = 0; i < group.size(); ++i) {
      auto node = (shared ? i : i / 3) % expected.size();
      group.get(i).add([&, node] { EXPECT_EQ(policy(), expected[node]); });
    }
    group.join();
  }
}

TEST(TestNumaThreadFactory, ClientBackgroundPoolBindsOnlyWhenRequested) {
  auto expected = expectedBindings();
  if (expected.empty()) GTEST_SKIP() << "NUMA binding unavailable";
  auto inherited = policy();
  net::ThreadPoolGroup::Config config;
  config.set_num_bg_threads(4);
  for (bool bind : {false, true}) {
    net::ThreadPoolGroup group("client", config, 2, bind);
    for (size_t i = 0; i < 2; ++i) {
      group.bgThreadPool().get(i).add(
          [&, i] { EXPECT_EQ(policy(), bind ? expected[i % expected.size()] : inherited); });
    }
    group.ioThreadPool().get(0).add([&] { EXPECT_EQ(policy(), inherited); });
    group.procThreadPool().get(0).add([&] { EXPECT_EQ(policy(), inherited); });
    group.stopAndJoin();
  }
}

TEST(TestNumaThreadFactory, CoroutineResumeAndWorkerResizeKeepBinding) {
  auto expected = expectedBindings();
  if (expected.empty()) GTEST_SKIP() << "NUMA binding unavailable";
  DynamicCoroutinesPool::Config config;
  config.set_threads_num(2);
  config.set_coroutines_num(2);
  DynamicCoroutinesPool pool(config, "bound_coros", 2, true);
  ASSERT_OK(pool.start());
  std::mutex mutex;
  std::set<int> observed;
  folly::coro::Baton release, resized;
  std::map<folly::CPUThreadPoolExecutor *, Policy> executors;
  folly::Baton<> started, finished;
  std::atomic<size_t> entered{}, done{};
  SCOPE_EXIT {
    release.post();
    pool.stopAndJoin();
  };
  for (size_t i = 0; i < 2; ++i) {
    pool.enqueue(folly::coro::co_invoke([&]() -> CoTask<void> {
      auto before = policy();
      auto *executor = dynamic_cast<folly::CPUThreadPoolExecutor *>(co_await folly::coro::co_current_executor);
      EXPECT_EQ(before.mode, MPOL_BIND);
      EXPECT_EQ(before.memory.size(), 1);
      if (before.memory.size() == 1) {
        std::lock_guard lock(mutex);
        observed.insert(*before.memory.begin());
        executors[executor] = before;
      }
      auto index = entered.fetch_add(1);
      if (index == 1) started.post();
      co_await release;
      co_await folly::coro::sleep(std::chrono::milliseconds(1));
      EXPECT_EQ(policy(), before);
      // Resize from a bound worker, so the other shard's new workers inherit the wrong node initially.
      if (index == 0) {
        EXPECT_TRUE(config.update(toml::parse("threads_num = 6"), true));
        resized.post();
      }
      co_await resized;
      EXPECT_EQ(policy(), before);
      if (executor) EXPECT_EQ(executor->numThreads(), 3);
      if (++done == 2) finished.post();
    }));
  }
  ASSERT_TRUE(started.try_wait_for(std::chrono::seconds(10)));
  EXPECT_EQ(observed.size(), std::min(expected.size(), size_t(2)));
  release.post();
  ASSERT_TRUE(finished.try_wait_for(std::chrono::seconds(10)));
  ASSERT_EQ(executors.size(), 2);
  // Occupy every worker to check newly created threads, not just the original ones.
  folly::Latch unblock(1);
  folly::Baton<> allWorkers;
  std::atomic<size_t> workers{};
  SCOPE_EXIT {
    unblock.count_down();
    pool.stopAndJoin();
  };
  for (const auto &[executor, expectedPolicy] : executors) {
    ASSERT_NE(executor, nullptr);
    for (int i = 0; i < 3; ++i) {
      executor->add([&, expectedPolicy = expectedPolicy] {
        EXPECT_EQ(policy(), expectedPolicy);
        if (++workers == 6) allWorkers.post();
        unblock.wait();
      });
    }
  }
  EXPECT_TRUE(allWorkers.try_wait_for(std::chrono::seconds(10)));
}
}  // namespace
}  // namespace hf3fs::test
