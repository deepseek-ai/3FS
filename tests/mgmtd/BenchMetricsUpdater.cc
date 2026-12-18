#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>

#include "MgmtdTestHelper.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/monitor/Recorder.h"
#include "mgmtd/background/MgmtdMetricsUpdater.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {

// Scene: a large synthetic cluster with many storage nodes, disks, and targets.
constexpr uint32_t kNumNodes = 300;
constexpr uint32_t kDisksPerNode = 60;
constexpr uint32_t kTargetsPerDisk = 17;
constexpr uint32_t kTargetsPerNode = kDisksPerNode * kTargetsPerDisk;
constexpr uint32_t kTotalTargets = kNumNodes * kTargetsPerNode;

class MetricsUpdaterBench : public ::testing::Test {
 protected:
  MetricsUpdaterBench() {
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
        auto res = co_await mgmtd.registerNode(
            mgmtd::RegisterNodeReq::create("clusterId", flat::NodeId(n), flat::NodeType::STORAGE),
            {});
        CO_ASSERT_OK(res);
      }

      // Populate routing info: one single-replica chain per target.
      CO_AWAIT_ASSERT_OK(MgmtdTestHelper(mgmtd).setRoutingInfo([&](flat::RoutingInfo &ri) {
        uint32_t targetId = 1;
        for (uint32_t n = 1; n <= kNumNodes; n++) {
          for (uint32_t d = 0; d < kDisksPerNode; d++) {
            for (uint32_t t = 0; t < kTargetsPerDisk; t++) {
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
              ti.diskIndex = d;
              ri.targets[ti.targetId] = ti;

              targetId++;
            }
          }
        }
      }));

      // Send one heartbeat per node to move them to CONNECTED.
      for (uint32_t n = 1; n <= kNumNodes; n++) {
        flat::HeartbeatInfo hb;
        hb.app.nodeId = flat::NodeId(n);
        hb.app.hostname = fmt::format("storage-{}", n);
        hb.app.pid = 200 + n;
        hb.app.releaseVersion = flat::ReleaseVersion(true, 200101, 1, 1000 + n, 0xABCD);

        flat::ServiceGroupInfo sgi;
        sgi.services.emplace("StorageService");
        sgi.endpoints.emplace_back(net::Address::fromString(fmt::format("127.0.0.{}:8000", (n % 254) + 1)));
        hb.app.serviceGroups.push_back(std::move(sgi));

        flat::StorageHeartbeatInfo shb;
        uint32_t baseTarget = (n - 1) * kTargetsPerNode + 1;
        for (uint32_t i = 0; i < kTargetsPerNode; i++) {
          flat::LocalTargetInfo lti;
          lti.targetId = flat::TargetId(baseTarget + i);
          lti.localState = flat::LocalTargetState::ONLINE;
          lti.chainId = flat::ChainId(baseTarget + i);
          lti.chainVersion = flat::ChainVersion(1);
          lti.diskIndex = i / kTargetsPerDisk;
          lti.usedSize = 1024ULL * 1024 * (baseTarget + i);
          shb.targets.push_back(lti);
        }
        hb.set(std::move(shb));
        hb.hbVersion = flat::HeartbeatVersion(1);

        auto res = co_await mgmtd.heartbeat(mgmtd::HeartbeatReq::create("clusterId", hb, now_), {});
        CO_ASSERT_OK(res);
      }
    }());
  }

  UtcTime now_ = UtcTime::fromMicroseconds(1'000'000);
  std::function<UtcTime()> generator_ = [this] { return now_; };
  MgmtdConfig defaultConfig_;
  std::shared_ptr<core::ServerEnv> env_;
  CPUExecutorGroup executor_{4, "BENCH"};
};

// Simulate the OLD behavior: hold data_ shared lock during both traversal AND reporting.
// The "reporting" is simulated by writing aggregated results to ValueRecorder-like sinks,
// which involves std::map lookups and string formatting — same work as recordCount().
static void simulateReportWork(const MgmtdData &data) {
  using PS = flat::PublicTargetState;

  // Simulate recordCount work: build count maps with string-formatted keys, then "report".
  std::map<String, int64_t> nodeStatusSink;
  for (const auto &[_, ni] : data.routingInfo.nodeMap()) {
    auto &base = ni.base();
    auto key = fmt::format("{}-{}", magic_enum::enum_name(base.type), magic_enum::enum_name(base.status));
    ++nodeStatusSink[key];
  }

  std::map<String, int64_t> targetStatusSink;
  std::map<String, int64_t> chainStatusSink;
  for (const auto &[cid, ci] : data.routingInfo.chains()) {
    size_t serving = 0;
    for (const auto &[tid, _] : ci.targets) {
      const auto &ti = data.routingInfo.getTargets().at(tid);
      auto key = fmt::format("{}-{}",
                             magic_enum::enum_name(ti.base().publicState),
                             magic_enum::enum_name(ti.base().localState));
      ++targetStatusSink[key];
      serving += (ti.base().publicState == PS::SERVING) ? 1 : 0;
    }
    auto status = (serving == ci.targets.size()) ? "SERVING-FULL" : "PARTIAL";
    ++chainStatusSink[fmt::format("{}-{}", ci.targets.size(), status)];
  }

  std::map<String, int64_t> releaseVersionSink;
  auto activeNode = flat::selectActiveNode();
  for (const auto &[_, ni] : data.routingInfo.nodeMap()) {
    if (!activeNode(ni.base())) continue;
    auto key = fmt::format("{}_{}", magic_enum::enum_name(ni.base().type), ni.base().app.releaseVersion);
    ++releaseVersionSink[key];
  }

  std::map<String, int64_t> orphanSink;
  for (const auto &[tid, ti] : data.routingInfo.orphanTargetsByTargetId) {
    if (ti.nodeId) {
      ++orphanSink[std::to_string(*ti.nodeId)];
    }
  }

  // Prevent dead-code elimination.
  EXPECT_GE(nodeStatusSink.size() + targetStatusSink.size() + chainStatusSink.size() + releaseVersionSink.size() +
                orphanSink.size(),
            0u);
}

// Compare data_ shared lock hold time: old (collect+report under lock) vs new (collect-only under lock).
TEST_F(MetricsUpdaterBench, LockHoldTimeComparison306kTargets) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  populateRoutingInfo(mgmtd);

  auto &state = MgmtdTestHelper(mgmtd).getState();

  folly::coro::blockingWait([&]() -> CoTask<void> {
    constexpr int kIterations = 50;

    // ---- OLD: lock held during collect + report ----
    int64_t totalOldLockUs = 0;
    for (int i = 0; i < kIterations; i++) {
      auto lockStart = std::chrono::steady_clock::now();
      {
        auto dataPtr = state.loadData();
        // Collect (traverse data).
        int64_t sink = 0;
        for (const auto &[_, ni] : dataPtr->routingInfo.nodeMap()) {
          sink += static_cast<int64_t>(ni.base().status);
        }
        for (const auto &[cid, ci] : dataPtr->routingInfo.chains()) {
          for (const auto &[tid, _] : ci.targets) {
            const auto &ti = dataPtr->routingInfo.getTargets().at(tid);
            sink += static_cast<int64_t>(ti.base().publicState);
          }
        }
        EXPECT_GE(sink, 0);
        // Report (string formatting + map operations) — still under lock.
        simulateReportWork(*dataPtr);
      }
      auto lockEnd = std::chrono::steady_clock::now();
      totalOldLockUs += std::chrono::duration_cast<std::chrono::microseconds>(lockEnd - lockStart).count();
    }

    // ---- NEW: lock held during collect only, report outside ----
    int64_t totalNewLockUs = 0;
    int64_t totalNewReportUs = 0;
    for (int i = 0; i < kIterations; i++) {
      // Collect under lock.
      auto lockStart = std::chrono::steady_clock::now();
      int64_t sink = 0;
      {
        auto dataPtr = state.loadData();
        for (const auto &[_, ni] : dataPtr->routingInfo.nodeMap()) {
          sink += static_cast<int64_t>(ni.base().status);
        }
        for (const auto &[cid, ci] : dataPtr->routingInfo.chains()) {
          for (const auto &[tid, _] : ci.targets) {
            const auto &ti = dataPtr->routingInfo.getTargets().at(tid);
            sink += static_cast<int64_t>(ti.base().publicState);
          }
        }
        EXPECT_GE(sink, 0);
      }
      auto lockEnd = std::chrono::steady_clock::now();
      totalNewLockUs += std::chrono::duration_cast<std::chrono::microseconds>(lockEnd - lockStart).count();

      // Report outside lock: re-acquire lock briefly just to get data for reporting.
      // In real code, this uses the snapshot. Here we simulate by re-acquiring and reporting.
      auto reportStart = std::chrono::steady_clock::now();
      {
        auto dataPtr = state.loadData();
        simulateReportWork(*dataPtr);
      }
      auto reportEnd = std::chrono::steady_clock::now();
      totalNewReportUs += std::chrono::duration_cast<std::chrono::microseconds>(reportEnd - reportStart).count();
    }

    auto avgOld = totalOldLockUs / kIterations;
    auto avgNewLock = totalNewLockUs / kIterations;
    auto avgNewReport = totalNewReportUs / kIterations;
    auto reduction = avgOld > 0 ? 100.0 * (avgOld - avgNewLock) / avgOld : 0.0;

    fmt::print(stderr,
               "\n======== Lock Hold Time Comparison (306k targets) ========\n"
               "  Nodes:             {}\n"
               "  Targets:           {}\n"
               "  Iterations:        {}\n"
               "\n"
               "  OLD (collect+report under lock):\n"
               "    Avg lock hold:   {} us ({:.2f} ms)\n"
               "\n"
               "  NEW (collect-only under lock):\n"
               "    Avg lock hold:   {} us ({:.2f} ms)\n"
               "    Avg report time: {} us ({:.2f} ms) [outside lock]\n"
               "\n"
               "  Lock hold reduction: {:.1f}%\n"
               "==========================================================\n",
               kNumNodes,
               kTotalTargets,
               kIterations,
               avgOld,
               avgOld / 1000.0,
               avgNewLock,
               avgNewLock / 1000.0,
               avgNewReport,
               avgNewReport / 1000.0,
               reduction);
    co_return;
  }());
}

// Benchmark MgmtdMetricsUpdater::update() end-to-end (optimized version).
TEST_F(MetricsUpdaterBench, UpdateMetrics306kTargets) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  populateRoutingInfo(mgmtd);

  MgmtdMetricsUpdater updater(MgmtdTestHelper(mgmtd).getState());

  folly::coro::blockingWait([&]() -> CoTask<void> {
    // Warmup.
    co_await updater.update();

    constexpr int kIterations = 100;

    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; i++) {
      co_await updater.update();
    }
    auto end = std::chrono::steady_clock::now();

    auto totalUs = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
    auto avgUs = totalUs / kIterations;

    fmt::print(stderr,
               "\n======== MetricsUpdater E2E Benchmark ========\n"
               "  Nodes:             {}\n"
               "  Targets:           {}\n"
               "  Chains:            {}\n"
               "  Iterations:        {}\n"
               "  Avg per update:    {} us ({:.2f} ms)\n"
               "===============================================\n",
               kNumNodes,
               kTotalTargets,
               kTotalTargets,
               kIterations,
               avgUs,
               avgUs / 1000.0);
  }());
}

}  // namespace
}  // namespace hf3fs::mgmtd::testing
