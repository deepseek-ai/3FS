#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>

#include "MgmtdTestHelper.h"
#include "common/kv/mem/MemKVEngine.h"
#include "mgmtd/ops/Include.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {

class MgmtdHeartbeatBench : public ::testing::Test {
 protected:
  static constexpr uint32_t kNumTargets = 1000;
  static constexpr flat::NodeId kStorageNodeId{flat::NodeId(1)};

  MgmtdHeartbeatBench() {
    flat::AppInfo info;
    info.nodeId = flat::NodeId(10000);
    info.clusterId = "clusterId";
    info.hostname = "hostname0";
    info.pid = 100;

    flat::ServiceGroupInfo sgi0;
    sgi0.services.insert("MgmtdService");
    sgi0.endpoints.push_back(net::Address::fromString("127.0.0.1:9999"));
    info.serviceGroups.push_back(std::move(sgi0));

    // Use long lease so it never expires during benchmarking.
    defaultConfig_.set_lease_length(3600_s);
    defaultConfig_.set_extend_lease_interval(0_s);
    defaultConfig_.set_suspicious_lease_interval(1800_s);
    // Disable timestamp check to avoid time-related failures.
    defaultConfig_.set_heartbeat_timestamp_valid_window(0_ms);
    defaultConfig_.set_allow_heartbeat_from_unregistered(false);

    env_ = std::make_shared<core::ServerEnv>();
    env_->setAppInfo(info);
    env_->setKvEngine(std::make_shared<kv::MemKVEngine>());
    env_->setUtcTimeGenerator(generator_);
    env_->setBackgroundExecutor(&executor_);
  }

  // Build a StorageHeartbeatInfo with kNumTargets targets.
  flat::HeartbeatInfo makeStorageHeartbeat(flat::HeartbeatVersion version) {
    flat::HeartbeatInfo hb;
    hb.app.nodeId = kStorageNodeId;
    hb.app.hostname = "storagehost";
    hb.app.pid = 200;

    flat::ServiceGroupInfo sgi;
    sgi.services.emplace("StorageService");
    sgi.endpoints.emplace_back(net::Address::fromString("127.0.0.1:8000"));
    hb.app.serviceGroups.push_back(std::move(sgi));

    flat::StorageHeartbeatInfo shb;
    shb.targets.reserve(kNumTargets);
    for (uint32_t i = 1; i <= kNumTargets; i++) {
      flat::LocalTargetInfo lti;
      lti.targetId = flat::TargetId(i);
      lti.localState = flat::LocalTargetState::ONLINE;
      lti.chainId = flat::ChainId(i);
      lti.chainVersion = flat::ChainVersion(1);
      lti.diskIndex = i % 12;
      lti.usedSize = 1024 * 1024 * i;
      shb.targets.push_back(lti);
    }
    hb.set(std::move(shb));
    hb.hbVersion = version;
    return hb;
  }

  UtcTime now_ = UtcTime::fromMicroseconds(1'000'000);
  std::function<UtcTime()> generator_ = [this] { return now_; };
  MgmtdConfig defaultConfig_;
  std::shared_ptr<core::ServerEnv> env_;
  CPUExecutorGroup executor_{4, "BENCH"};
};

CoTryTask<mgmtd::RegisterNodeRsp> registerNode(MgmtdOperator &mgmtd,
                                               const String &clusterId,
                                               flat::NodeId nodeId,
                                               flat::NodeType type) {
  co_return co_await mgmtd.registerNode(mgmtd::RegisterNodeReq::create(clusterId, nodeId, type), {});
}

TEST_F(MgmtdHeartbeatBench, Heartbeat1000Targets) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // 1. Establish lease.
    co_await MgmtdTestHelper(mgmtd).extendLease();

    // 2. Register the storage node.
    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", kStorageNodeId, flat::NodeType::STORAGE));

    // 3. Populate routing info with kNumTargets chains and targets.
    CO_AWAIT_ASSERT_OK(MgmtdTestHelper(mgmtd).setRoutingInfo([&](flat::RoutingInfo &ri) {
      for (uint32_t i = 1; i <= kNumTargets; i++) {
        // One single-replica chain per target.
        flat::ChainInfo chain;
        chain.chainId = flat::ChainId(i);
        chain.chainVersion = flat::ChainVersion(1);
        flat::ChainTargetInfo cti;
        cti.targetId = flat::TargetId(i);
        cti.publicState = flat::PublicTargetState::SERVING;
        chain.targets.push_back(cti);
        ri.chains[chain.chainId] = chain;

        flat::TargetInfo ti;
        ti.targetId = flat::TargetId(i);
        ti.publicState = flat::PublicTargetState::SERVING;
        ti.localState = flat::LocalTargetState::ONLINE;
        ti.chainId = flat::ChainId(i);
        ti.nodeId = kStorageNodeId;
        ti.diskIndex = i % 12;
        ri.targets[ti.targetId] = ti;
      }
    }));

    // 4. Warmup: first heartbeat moves node to CONNECTED.
    {
      auto hb = makeStorageHeartbeat(flat::HeartbeatVersion{1});
      CO_AWAIT_ASSERT_OK(mgmtd.heartbeat(mgmtd::HeartbeatReq::create("clusterId", hb, now_), {}));
    }

    // 5. Benchmark loop.
    constexpr int kIterations = 10000;
    auto hb = makeStorageHeartbeat(flat::HeartbeatVersion{2});

    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; i++) {
      now_ = UtcTime::fromMicroseconds(1'000'000 + i + 2);
      hb.hbVersion = flat::HeartbeatVersion(i + 2);
      auto res = co_await mgmtd.heartbeat(mgmtd::HeartbeatReq::create("clusterId", hb, now_), {});
      CO_ASSERT_OK(res);
    }
    auto end = std::chrono::steady_clock::now();

    auto totalUs = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
    auto avgUs = totalUs / kIterations;
    auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    fmt::print(stderr,
               "\n======== Heartbeat Benchmark ========\n"
               "  Targets per node:  {}\n"
               "  Iterations:        {}\n"
               "  Total time:        {} ms\n"
               "  Avg per heartbeat: {} us\n"
               "  Throughput:        {:.0f} heartbeats/s\n"
               "=====================================\n",
               kNumTargets,
               kIterations,
               totalMs,
               avgUs,
               kIterations * 1'000'000.0 / totalUs);
  }());
}

}  // namespace hf3fs::mgmtd::testing
