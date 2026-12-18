#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>

#include "MgmtdTestHelper.h"
#include "common/kv/mem/MemKVEngine.h"
#include "mgmtd/ops/Include.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {

// Simulate a large synthetic cluster with one target per chain.
constexpr uint32_t kNumNodes = 600;
constexpr uint32_t kTargetsPerNode = 500;
constexpr uint32_t kTotalTargets = kNumNodes * kTargetsPerNode;

class GetRoutingInfoBench : public ::testing::Test {
 protected:
  GetRoutingInfoBench() {
    flat::AppInfo info;
    info.nodeId = flat::NodeId(10000);
    info.clusterId = "clusterId";
    info.hostname = "mgmtd-host";
    info.pid = 100;

    flat::ServiceGroupInfo sgi0;
    sgi0.services.insert("MgmtdService");
    sgi0.endpoints.push_back(net::Address::fromString("127.0.0.1:9999"));
    info.serviceGroups.push_back(std::move(sgi0));

    defaultConfig_.set_lease_length(3600_s);
    defaultConfig_.set_extend_lease_interval(0_s);
    defaultConfig_.set_suspicious_lease_interval(1800_s);
    defaultConfig_.set_heartbeat_timestamp_valid_window(0_ms);
    defaultConfig_.set_allow_heartbeat_from_unregistered(false);

    env_ = std::make_shared<core::ServerEnv>();
    env_->setAppInfo(info);
    env_->setKvEngine(std::make_shared<kv::MemKVEngine>());
    env_->setUtcTimeGenerator(generator_);
    env_->setBackgroundExecutor(&executor_);
  }

  void populateRoutingInfo(MgmtdOperator &mgmtd) {
    folly::coro::blockingWait([&]() -> CoTask<void> {
      co_await MgmtdTestHelper(mgmtd).extendLease();

      // Register all storage nodes.
      for (uint32_t n = 1; n <= kNumNodes; n++) {
        CO_AWAIT_ASSERT_OK(
            mgmtd.registerNode(mgmtd::RegisterNodeReq::create("clusterId", flat::NodeId(n), flat::NodeType::STORAGE),
                               {}));
      }

      // Populate routing info: one single-replica chain per target.
      CO_AWAIT_ASSERT_OK(MgmtdTestHelper(mgmtd).setRoutingInfo([&](flat::RoutingInfo &ri) {
        uint32_t targetId = 1;
        for (uint32_t n = 1; n <= kNumNodes; n++) {
          for (uint32_t t = 0; t < kTargetsPerNode; t++) {
            flat::ChainInfo chain;
            chain.chainId = flat::ChainId(targetId);
            chain.chainVersion = flat::ChainVersion(1);
            flat::ChainTargetInfo cti;
            cti.targetId = flat::TargetId(targetId);
            cti.publicState = flat::PublicTargetState::SERVING;
            chain.targets.push_back(cti);
            ri.chains[chain.chainId] = chain;

            flat::TargetInfo ti;
            ti.targetId = flat::TargetId(targetId);
            ti.publicState = flat::PublicTargetState::SERVING;
            ti.localState = flat::LocalTargetState::ONLINE;
            ti.chainId = flat::ChainId(targetId);
            ti.nodeId = flat::NodeId(n);
            ti.diskIndex = t % 12;
            ri.targets[ti.targetId] = ti;

            targetId++;
          }
        }
      }));
    }());
  }

  UtcTime now_ = UtcTime::fromMicroseconds(1'000'000);
  std::function<UtcTime()> generator_ = [this] { return now_; };
  MgmtdConfig defaultConfig_;
  std::shared_ptr<core::ServerEnv> env_;
  CPUExecutorGroup executor_{4, "BENCH"};
};

// ============================================================================
// Benchmark: measure getRoutingInfo lock-hold time (cache miss vs cache hit)
// and compare against a baseline deep-copy simulation.
// ============================================================================

TEST_F(GetRoutingInfoBench, LockHoldTime300kTargets) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  populateRoutingInfo(mgmtd);

  auto &state = MgmtdTestHelper(mgmtd).getState();

  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr int kIterations = 50;

    // ---- Baseline: simulate the OLD getRoutingInfo behavior (deep copy every time) ----
    // This manually reproduces the pre-optimization code path:
    //   1. Build flat::RoutingInfo from internal maps (deep copy)
    //   2. Copy into cache (another deep copy)
    //   3. Return the result
    int64_t totalBaselineUs = 0;
    for (int i = 0; i < kIterations; i++) {
      auto lockStart = std::chrono::steady_clock::now();
      {
        auto dataPtr = state.loadData();
        const auto &info = dataPtr->routingInfo;

        // Step 1: Build result by deep-copying from internal maps (same as old code).
        flat::RoutingInfo res;
        res.routingInfoVersion = info.routingInfoVersion;
        for (const auto &[id, nw] : info.nodeMap()) {
          res.nodes[id] = nw.base();
        }
        res.chainTables = info.chainTables;
        for (const auto &[k, v] : info.chains()) {
          res.chains[k] = v;
        }
        for (const auto &[k, v] : info.getTargets()) {
          res.targets[k] = v.base();
        }
        res.crEcMappings = info.crEcMappings;

        // Step 2: Simulate copy into cache (old code did *cachePtr = res).
        auto cacheCopy = res;  // NOLINT: intentional copy to simulate old behavior

        // Step 3: res would be returned — prevent dead-code elimination.
        EXPECT_GT(res.targets.size(), 0u);
        EXPECT_GT(cacheCopy.targets.size(), 0u);
      }
      auto lockEnd = std::chrono::steady_clock::now();
      totalBaselineUs += std::chrono::duration_cast<std::chrono::microseconds>(lockEnd - lockStart).count();
    }

    // ---- Optimized: call the real getRoutingInfo (shared_ptr cache) ----
    // First call is a cache miss (builds shared_ptr).
    // Subsequent calls with same version are cache hits (returns shared_ptr, no copy).

    // Cache miss measurement: use version=0 (force refresh, bypasses cache read).
    // This always rebuilds from internal maps — measures the build cost.
    int64_t totalCacheMissUs = 0;
    for (int i = 0; i < kIterations; i++) {
      // Invalidate cache by bumping routing info version.
      {
        auto cachePtr = state.routingInfoCaches_.routingInfoCache.wlock();
        *cachePtr = nullptr;
      }
      state.rcuUpdateData([](MgmtdData &data) {
        data.routingInfo.routingInfoVersion = flat::RoutingInfoVersion(data.routingInfo.routingInfoVersion + 1);
      });

      auto lockStart = std::chrono::steady_clock::now();
      {
        auto dataPtr = state.loadData();
        // Use version=1, which is less than current version, so it returns data.
        // Cache is empty, so this is a cache miss — builds + stores in cache.
        auto result = dataPtr->getRoutingInfo(flat::RoutingInfoVersion(1), state.config_, state.routingInfoCaches_);
        EXPECT_TRUE(result != nullptr);
        EXPECT_GT(result->targets.size(), 0u);
      }
      auto lockEnd = std::chrono::steady_clock::now();
      totalCacheMissUs += std::chrono::duration_cast<std::chrono::microseconds>(lockEnd - lockStart).count();
    }

    // Cache hit measurement: use version=1 (non-zero, cache lookup enabled).
    // First, ensure cache is populated with current version.
    {
      auto dataPtr = state.loadData();
      auto result = dataPtr->getRoutingInfo(flat::RoutingInfoVersion(1), state.config_, state.routingInfoCaches_);
      EXPECT_TRUE(result != nullptr);
    }

    int64_t totalCacheHitUs = 0;
    for (int i = 0; i < kIterations; i++) {
      auto lockStart = std::chrono::steady_clock::now();
      {
        auto dataPtr = state.loadData();
        // version=1 with cache populated — should be a cache hit (returns shared_ptr).
        auto result = dataPtr->getRoutingInfo(flat::RoutingInfoVersion(1), state.config_, state.routingInfoCaches_);
        EXPECT_TRUE(result != nullptr);
        EXPECT_GT(result->targets.size(), 0u);
      }
      auto lockEnd = std::chrono::steady_clock::now();
      totalCacheHitUs += std::chrono::duration_cast<std::chrono::microseconds>(lockEnd - lockStart).count();
    }

    // ---- Handle-level comparison: simulate GetRoutingInfoOperation::handle() ----
    // OLD handle(): deep copy *cachedInfo into response INSIDE lock scope.
    // NEW handle(): get shared_ptr inside lock, deep copy OUTSIDE lock scope.

    // Ensure cache is populated.
    {
      auto dataPtr = state.loadData();
      auto result = dataPtr->getRoutingInfo(flat::RoutingInfoVersion(1), state.config_, state.routingInfoCaches_);
      EXPECT_TRUE(result != nullptr);
    }

    // OLD handle: lock { getRoutingInfo + deep copy into response }
    int64_t totalOldHandleLockUs = 0;
    for (int i = 0; i < kIterations; i++) {
      auto lockStart = std::chrono::steady_clock::now();
      {
        auto dataPtr = state.loadData();
        auto cachedInfo = dataPtr->getRoutingInfo(flat::RoutingInfoVersion(1), state.config_, state.routingInfoCaches_);
        // Deep copy into response while still holding the lock (old behavior).
        auto rsp = GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>(*cachedInfo));
        EXPECT_TRUE(bool(rsp.info));
        EXPECT_GT(rsp.info->targets.size(), 0u);
      }
      auto lockEnd = std::chrono::steady_clock::now();
      totalOldHandleLockUs += std::chrono::duration_cast<std::chrono::microseconds>(lockEnd - lockStart).count();
    }

    // NEW handle: lock { getRoutingInfo } unlock; deep copy into response
    int64_t totalNewHandleLockUs = 0;
    int64_t totalNewHandleCopyUs = 0;
    for (int i = 0; i < kIterations; i++) {
      std::shared_ptr<const flat::RoutingInfo> cachedInfo;
      auto lockStart = std::chrono::steady_clock::now();
      {
        auto dataPtr = state.loadData();
        cachedInfo = dataPtr->getRoutingInfo(flat::RoutingInfoVersion(1), state.config_, state.routingInfoCaches_);
      }
      auto lockEnd = std::chrono::steady_clock::now();
      totalNewHandleLockUs += std::chrono::duration_cast<std::chrono::microseconds>(lockEnd - lockStart).count();

      // Deep copy outside the lock.
      auto copyStart = std::chrono::steady_clock::now();
      auto rsp = GetRoutingInfoRsp::create(std::make_shared<flat::RoutingInfo>(*cachedInfo));
      EXPECT_TRUE(bool(rsp.info));
      EXPECT_GT(rsp.info->targets.size(), 0u);
      auto copyEnd = std::chrono::steady_clock::now();
      totalNewHandleCopyUs += std::chrono::duration_cast<std::chrono::microseconds>(copyEnd - copyStart).count();
    }

    auto avgBaseline = totalBaselineUs / kIterations;
    auto avgCacheMiss = totalCacheMissUs / kIterations;
    auto avgCacheHit = totalCacheHitUs / kIterations;
    auto avgOldHandle = totalOldHandleLockUs / kIterations;
    auto avgNewHandleLock = totalNewHandleLockUs / kIterations;
    auto avgNewHandleCopy = totalNewHandleCopyUs / kIterations;
    auto missReduction = avgBaseline > 0 ? 100.0 * (avgBaseline - avgCacheMiss) / avgBaseline : 0.0;
    auto hitReduction = avgBaseline > 0 ? 100.0 * (avgBaseline - avgCacheHit) / avgBaseline : 0.0;
    auto handleReduction = avgOldHandle > 0 ? 100.0 * (avgOldHandle - avgNewHandleLock) / avgOldHandle : 0.0;

    fmt::print(stderr,
               "\n======== GetRoutingInfo Lock-Hold Benchmark (300k targets) ========\n"
               "  Nodes:                 {}\n"
               "  Targets:               {}\n"
               "  Chains:                {}\n"
               "  Iterations:            {}\n"
               "\n"
               "  BASELINE (old: build + copy-to-cache, every call):\n"
               "    Avg lock hold:       {} us ({:.2f} ms)\n"
               "\n"
               "  OPTIMIZED cache miss (build into shared_ptr, store in cache):\n"
               "    Avg lock hold:       {} us ({:.2f} ms)\n"
               "    vs baseline:         {:.1f}% reduction\n"
               "\n"
               "  OPTIMIZED cache hit (return shared_ptr, zero copy):\n"
               "    Avg lock hold:       {} us ({:.2f} ms)\n"
               "    vs baseline:         {:.1f}% reduction\n"
               "\n"
               "  ---- handle() level (cache hit, end-to-end response build) ----\n"
               "  OLD handle (deep copy INSIDE lock):\n"
               "    Avg lock hold:       {} us ({:.2f} ms)\n"
               "\n"
               "  NEW handle (deep copy OUTSIDE lock):\n"
               "    Avg lock hold:       {} us ({:.2f} ms)\n"
               "    Avg copy time:       {} us ({:.2f} ms) [outside lock]\n"
               "    Lock hold reduction: {:.1f}%\n"
               "==================================================================\n",
               kNumNodes,
               kTotalTargets,
               kTotalTargets,
               kIterations,
               avgBaseline,
               avgBaseline / 1000.0,
               avgCacheMiss,
               avgCacheMiss / 1000.0,
               missReduction,
               avgCacheHit,
               avgCacheHit / 1000.0,
               hitReduction,
               avgOldHandle,
               avgOldHandle / 1000.0,
               avgNewHandleLock,
               avgNewHandleLock / 1000.0,
               avgNewHandleCopy,
               avgNewHandleCopy / 1000.0,
               handleReduction);
    co_return;
  }());
}

// ============================================================================
// Benchmark: concurrent GetRoutingInfo RPC simulation.
// Multiple coroutines call getRoutingInfo concurrently while a writer
// periodically bumps the routing info version (simulating real-world contention).
// ============================================================================

TEST_F(GetRoutingInfoBench, ConcurrentGetRoutingInfo300kTargets) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  populateRoutingInfo(mgmtd);

  auto &state = MgmtdTestHelper(mgmtd).getState();

  folly::CPUThreadPoolExecutor threadPool(8);

  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr int kRounds = 10;
    constexpr int kReadersPerRound = 100;

    fmt::print(stderr,
               "\n======== Concurrent GetRoutingInfo Benchmark (300k targets) ========\n"
               "  Nodes:                 {}\n"
               "  Targets:               {}\n"
               "  Readers per round:     {}\n"
               "  Rounds:                {}\n"
               "====================================================================\n\n",
               kNumNodes,
               kTotalTargets,
               kReadersPerRound,
               kRounds);

    for (int round = 0; round < kRounds; round++) {
      // Bump version to invalidate cache (simulates routing info update).
      {
        auto cachePtr = state.routingInfoCaches_.routingInfoCache.wlock();
        *cachePtr = nullptr;
      }
      state.rcuUpdateData([](MgmtdData &data) {
        data.routingInfo.routingInfoVersion = flat::RoutingInfoVersion(data.routingInfo.routingInfoVersion + 1);
      });

      // Launch concurrent readers.
      auto start = std::chrono::steady_clock::now();
      std::vector<folly::SemiFuture<folly::Unit>> futures;
      futures.reserve(kReadersPerRound);
      for (int r = 0; r < kReadersPerRound; r++) {
        futures.push_back(folly::coro::co_invoke([&]() -> CoTask<void> {
                            auto dataPtr = state.loadData();
                            auto result = dataPtr->getRoutingInfo(flat::RoutingInfoVersion(1),
                                                                  state.config_,
                                                                  state.routingInfoCaches_);
                            CO_ASSERT_TRUE(result != nullptr);
                            CO_ASSERT_GT(result->targets.size(), 0u);
                          })
                              .scheduleOn(&threadPool)
                              .start());
      }
      co_await folly::coro::collectAllRange(std::move(futures));
      auto end = std::chrono::steady_clock::now();

      auto roundUs = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
      fmt::print(stderr,
                 "  Round {:2d}: {} readers  wall_time={:6d} us ({:.2f} ms)  avg/reader={:6d} us\n",
                 round + 1,
                 kReadersPerRound,
                 roundUs,
                 roundUs / 1000.0,
                 roundUs / kReadersPerRound);
    }

    fmt::print(stderr, "====================================================================\n");
  }());
}

}  // namespace
}  // namespace hf3fs::mgmtd::testing
