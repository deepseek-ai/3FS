#include <algorithm>
#include <chrono>
#include <cstddef>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/logging/xlog.h>
#include <gflags/gflags.h>
#include <gtest/gtest-param-test.h>
#include <gtest/gtest-typed-test.h>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <optional>
#include <thread>
#include <vector>

#include "client/storage/StorageClientInMem.h"
#include "common/app/NodeId.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/mgmtd/ChainRef.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"
#include "gtest/gtest.h"
#include "meta/components/BalancedChainAllocator.h"
#include "meta/components/ChainAllocator.h"
#include "tests/meta/MetaTestBase.h"

DEFINE_int64(chain_alloc_test, 10000, "files in test chain allocator");

namespace hf3fs::meta::server {

template <typename KV>
class TestRoundRobinChainAllocator : public MetaTestBase<KV> {};

using KVTypes = ::testing::Types<mem::MemKV, fdb::DB>;
TYPED_TEST_SUITE(TestRoundRobinChainAllocator, KVTypes);

TYPED_TEST(TestRoundRobinChainAllocator, basic) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto mgmtd = cluster.mgmtdClient();
    RoundRobinChainAllocator alloc(mgmtd);

    auto empty = Layout::newEmpty(flat::ChainTableId(1), flat::ChainTableVersion(0), 512 << 10, 16);
    CO_ASSERT_OK(co_await alloc.checkLayoutValid(empty));
    CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
    CO_ASSERT_TRUE(empty.valid(false));
  }());
}

TYPED_TEST(TestRoundRobinChainAllocator, LegacyDirectoryCounterIsPreserved) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto &meta = cluster.meta().getOperator();
    RoundRobinChainAllocator alloc(cluster.mgmtdClient());

    // Seed a legacy persisted directory, including a non-default counter.
    // New code must retain these fields without using or advancing the counter.
    READ_WRITE_TRANSACTION_OK({
      auto root = co_await Inode::load(*txn, InodeId::root());
      CO_ASSERT_OK(root);
      CO_ASSERT_TRUE(root->has_value());
      root->value().acl.iflags |= FS_CHAIN_ALLOCATION_FL;
      root->value().asDirectory().chainAllocCounter = 123456789;
      CO_ASSERT_OK(co_await root->value().store(*txn));
    });

    for (size_t i = 0; i < 16; i++) {
      auto result = co_await meta.create({SUPER_USER, folly::to<std::string>(i), std::nullopt, OpenFlags(), p644});
      CO_ASSERT_OK(result);
      CO_ASSERT_OK(co_await alloc.checkLayoutValid(result->stat.asFile().layout));
    }

    // Force an unrelated inode write, then reload the serialized directory.
    CO_ASSERT_OK(co_await meta.setAttr(
        SetAttrReq::setIFlags(SUPER_USER, InodeId::root(), IFlags(FS_CHAIN_ALLOCATION_FL | FS_HUGE_FILE_FL))));
    READ_ONLY_TRANSACTION({
      auto root = co_await Inode::load(*txn, InodeId::root());
      CO_ASSERT_OK(root);
      CO_ASSERT_TRUE(root->has_value());
      CO_ASSERT_EQ(root->value().asDirectory().chainAllocCounter, 123456789);
      CO_ASSERT_TRUE(root->value().acl.iflags & FS_CHAIN_ALLOCATION_FL);
      CO_ASSERT_TRUE(root->value().acl.iflags & FS_HUGE_FILE_FL);
    });
  }());
}

TYPED_TEST(TestRoundRobinChainAllocator, balance) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto cluster = this->createMockCluster();
    auto mgmtd = cluster.mgmtdClient();
    RoundRobinChainAllocator alloc(mgmtd);

    for (auto tableId :
         std::vector<flat::ChainTableId>{flat::ChainTableId(1), flat::ChainTableId(2), flat::ChainTableId(3)}) {
      auto routing = mgmtd->getRoutingInfo();
      auto chainCount = routing->raw()->getChainTable(tableId, flat::ChainTableVersion(0))->chains.size();

      std::map<flat::ChainId, size_t> map;
      std::vector<size_t> stripeSizes{1, 2, 4, 8, 30, 32, 60, 64, 120, 128, 240, 256, 512};
      for (int i = 0; i < FLAGS_chain_alloc_test; i++) {
        auto stripe = 1000000u;
        while (stripe > chainCount) {
          stripe = stripeSizes.at(folly::Random::rand64(stripeSizes.size()));
        }
        auto empty = Layout::newEmpty(tableId, 512 << 10, stripe);
        auto emptyCheck = co_await alloc.checkLayoutValid(empty);
        CO_ASSERT_OK(emptyCheck);
        CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
        CO_ASSERT_TRUE(empty.valid(false));
        CO_ASSERT_OK(co_await alloc.checkLayoutValid(empty));

        size_t begin = chainCount;
        std::set<flat::ChainId> set;
        for (auto chain : empty.getChainIndexList()) {
          auto index = chain % chainCount ? chain % chainCount : chainCount;
          auto ref = flat::ChainRef(empty.tableId, empty.tableVersion, index);
          auto id = routing->raw()->getChainId(ref);
          CO_ASSERT_TRUE(id.has_value());
          CO_ASSERT_FALSE(set.contains(*id));
          set.emplace(*id);
          map[*id]++;
          begin = std::min(index, begin);
        }

        if (chainCount % stripe == 0 && stripe != 1) {
          CO_ASSERT_EQ(begin % stripe, 1)
              << fmt::format("{} {} {}", stripe, begin, fmt::join(set.begin(), set.end(), ","));
        }
      }

      size_t min = map.begin()->second, max = map.begin()->second;
      for (auto [id, cnt] : map) {
        (void)id;
        min = std::min(cnt, min);
        max = std::max(cnt, max);
      }
      CO_ASSERT_EQ(map.size(), chainCount);
      CO_ASSERT_GE(min + stripeSizes.size(), max);
    }
  }());
}

template <typename KV>
class TestBalancedChainAllocator : public MetaTestBase<KV> {};

using KVTypes1 = ::testing::Types<mem::MemKV>;
TYPED_TEST_SUITE(TestBalancedChainAllocator, KVTypes1);

TYPED_TEST(TestBalancedChainAllocator, basic) {
  CPUExecutorGroup exec(1, "exec");
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto diskSize = 10ull << 40;  // 10TB
    MockCluster::Config config;
    config.chain_tables(0).set_num_chains(1024);
    auto &allocConfig = config.mock_meta().balanced_chain_allocator();
    allocConfig.set_query_disk_interval(50_ms);
    allocConfig.set_update_state_interval(100_ms);
    allocConfig.set_emergency_threshold(0.9);
    allocConfig.set_low_threshold(0.8);
    allocConfig.set_expected_disk_capacity(diskSize);

    auto cluster = this->createMockCluster(config);
    auto mgmtd = cluster.mgmtdClient();
    auto storage =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster.meta().getStorageClientSharedPtr());
    CO_ASSERT_TRUE(storage != nullptr);

    // set mock diskspace
    const auto spaceInfo = storage::SpaceInfo{.path = "/path/to/data",
                                              .capacity = diskSize,
                                              .free = (size_t)(diskSize * 0.7),
                                              .available = (size_t)(diskSize * 0.7),
                                              .targetIds = {},
                                              .manufacturer = "intel"};
    auto routing = mgmtd->getRoutingInfo();
    auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
    auto nodeIds = std::vector<flat::NodeId>();
    for (auto &node : nodes) {
      nodeIds.push_back(node.app.nodeId);
    }
    auto chainToTargets = std::vector<std::vector<flat::TargetId>>();
    for (size_t idx = 0; idx < routing->raw()->getChainTable(flat::ChainTableId{1})->chains.size(); idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{flat::ChainTableId(1), flat::ChainTableVersion{0}, idx + 1});
      chainToTargets.push_back({});
      for (auto target : chain->targets) {
        chainToTargets[idx].push_back(target.targetId);
      }
    }
    auto getTargetIds = [&](size_t start, size_t cnt) {
      std::vector<flat::TargetId> targetIds;
      for (size_t idx = start; idx < start + cnt; idx++) {
        for (auto targetId : chainToTargets[idx]) {
          targetIds.push_back(targetId);
        }
      }
      return targetIds;
    };

    {
      std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
      auto rsp = storage::SpaceInfoRsp{.spaceInfos = {spaceInfo}};
      rsp.spaceInfos[0].targetIds = getTargetIds(0, chainToTargets.size());
      spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
      *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
    }

    BalancedChainAllocator alloc(mgmtd, storage, allocConfig);
    alloc.start(exec);
    SCOPE_EXIT { alloc.stopAndJoin(); };

    // balanced chain allocator not enabled, just fallback to round robin
    for (int i = 0; i < 1000; i++) {
      auto empty = Layout::newEmpty(flat::ChainTableId(1), flat::ChainTableVersion(0), 512 << 10, 16);
      CO_ASSERT_OK(co_await alloc.checkLayoutValid(empty));
      CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
      CO_ASSERT_TRUE(empty.valid(false));
    }

    allocConfig.set_enable(true);
    allocConfig.set_chain_table(flat::ChainTableId{1});
    allocConfig.set_bucket_size(chainToTargets.size());
    allocConfig.set_stripe_size(32);
    std::this_thread::sleep_for(1_s);

    // different stripe size
    {
      auto empty = Layout::newEmpty(flat::ChainTableId(1), 512 << 10, 33);
      auto emptyCheck = co_await alloc.checkLayoutValid(empty);
      CO_ASSERT_OK(emptyCheck);
      CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
      CO_ASSERT_TRUE(empty.valid(false));
      CO_ASSERT_OK(co_await alloc.checkLayoutValid(empty));
    }
    // allocate for other chain table, should fallback to round robin allocator
    {
      auto empty = Layout::newEmpty(flat::ChainTableId(2), 512 << 10, 64);
      auto emptyCheck = co_await alloc.checkLayoutValid(empty);
      CO_ASSERT_OK(emptyCheck);
      CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
      CO_ASSERT_TRUE(empty.valid(false));
      CO_ASSERT_OK(co_await alloc.checkLayoutValid(empty));
    }

    // not balanced space
    for (auto &[p2c, arg] : std::array{
             std::make_tuple(false, 0.0),
             std::make_tuple(false, 0.5),
             std::make_tuple(true, 0.25),
         }) {
      if (p2c) {
        allocConfig.set_selection_strategy("p2c");
        allocConfig.set_p2c_preference_fraction(1 - arg);
      } else {
        allocConfig.set_selection_strategy("weighted");
        if (folly::Random::oneIn(2)) {
          allocConfig.set_weighted_min_healthy_ratio(0);
          allocConfig.set_weighted_low_bucket_multiplier(arg);
        } else {
          allocConfig.set_weighted_min_healthy_ratio(1);
          allocConfig.set_weighted_low_bucket_multiplier(0);
          allocConfig.set_weighted_low_bucket_boost_multiplier(arg);
        }
      }

      for (auto &[healthy, low, emergency] : std::array{
               std::make_tuple(4, 0, 0),
               std::make_tuple(2, 2, 0),
               std::make_tuple(2, 0, 2),
               std::make_tuple(1, 2, 1),
               std::make_tuple(2, 2, 0),
           }) {
        double expectedLowPercent = 0;
        if (p2c) {
          if (healthy && low) {
            auto healthyp = double(healthy) / (healthy + low);
            auto lowp = 1 - healthyp;
            expectedLowPercent = arg * 2 * healthyp * lowp + lowp * lowp;
          }
        } else {
          expectedLowPercent = (arg * low) / (healthy + arg * low);
        }

        size_t buckets = healthy + low + emergency;
        size_t bucketSize = chainToTargets.size() / buckets;
        CO_ASSERT_EQ(chainToTargets.size() % buckets, 0);

        auto healthyTargets = getTargetIds(0, healthy * bucketSize);
        auto lowTargets = getTargetIds((healthy)*bucketSize, low * bucketSize);
        auto emergencyTargets = getTargetIds((healthy + low) * bucketSize, emergency * bucketSize);

        std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
        auto rsp = storage::SpaceInfoRsp{.spaceInfos = {spaceInfo, spaceInfo, spaceInfo}};
        rsp.spaceInfos[0].targetIds = healthyTargets;
        rsp.spaceInfos[1].targetIds = lowTargets;
        rsp.spaceInfos[1].free = 0.15 * diskSize;
        rsp.spaceInfos[2].targetIds = emergencyTargets;
        rsp.spaceInfos[2].free = 0.05 * diskSize;
        spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
        *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;

        allocConfig.set_bucket_size(bucketSize);
        std::this_thread::sleep_for(1_s);

        auto tableId = flat::ChainTableId(1);
        std::map<size_t, size_t> bucketMap;
        std::map<flat::ChainId, size_t> chainMap;
        auto start = SteadyClock::now();

        auto concurrency = 16;
        auto executor = std::make_shared<folly::CPUThreadPoolExecutor>(concurrency);
        std::mutex mutex;

        const int numBatches = concurrency;
        int iterationsPerBatch = FLAGS_chain_alloc_test / numBatches;
        int remainingIterations = FLAGS_chain_alloc_test % numBatches;

        std::vector<folly::coro::Task<void>> tasks;

        for (int batch = 0; batch < numBatches; batch++) {
          int startIter = batch * iterationsPerBatch;
          int endIter = startIter + iterationsPerBatch + (batch == numBatches - 1 ? remainingIterations : 0);

          if (startIter >= endIter) continue;

          tasks.push_back(folly::coro::co_invoke([&alloc,
                                                  &allocConfig,
                                                  tableId,
                                                  routing,
                                                  executor,
                                                  startIter,
                                                  endIter,
                                                  &bucketMap,
                                                  &chainMap,
                                                  &mutex,
                                                  bucketSize]() -> folly::coro::Task<void> {
            std::map<size_t, size_t> localBucketMap;
            std::map<flat::ChainId, size_t> localChainMap;

            for (int i = startIter; i < endIter; i++) {
              auto stripe = allocConfig.stripe_size();
              auto empty = Layout::newEmpty(tableId, 512 << 10, stripe);

              auto emptyCheck = co_await alloc.checkLayoutValid(empty);
              CO_ASSERT_OK(emptyCheck);

              CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
              CO_ASSERT_TRUE(empty.valid(false));
              CO_ASSERT_OK(co_await alloc.checkLayoutValid(empty));

              auto range = std::get<Layout::ChainRange>(empty.chains);
              auto bucketId = (range.baseIndex - 1) / bucketSize;
              localBucketMap[bucketId]++;
              auto crossBucket = ((range.baseIndex - 1 + empty.stripeSize - 1) / bucketSize) != bucketId;
              CO_ASSERT_FALSE(crossBucket);

              size_t begin = 10000000;
              std::set<flat::ChainId> set;
              for (auto index : empty.getChainIndexList()) {
                auto ref = flat::ChainRef(empty.tableId, empty.tableVersion, index);
                auto id = routing->raw()->getChainId(ref);
                CO_ASSERT_TRUE(id.has_value());
                CO_ASSERT_FALSE(set.contains(*id));
                set.emplace(*id);
                localChainMap[*id]++;
                begin = std::min((size_t)index, begin);
              }

              if (stripe != 1) {
                CO_ASSERT_EQ(begin % stripe, 1)
                    << fmt::format("{} {} {}", stripe, begin, fmt::join(set.begin(), set.end(), ","));
              }
            }

            {
              std::lock_guard<std::mutex> lock(mutex);
              for (const auto &[bucketId, count] : localBucketMap) {
                bucketMap[bucketId] += count;
              }
              for (const auto &[chainId, count] : localChainMap) {
                chainMap[chainId] += count;
              }
            }

            co_return;
          }));
        }

        co_await folly::coro::collectAllRange(std::move(tasks));

        auto duration = SteadyClock::now() - start;
        fmt::println("{} {}ms",
                     FLAGS_chain_alloc_test,
                     std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());

        // prefer healthy or low bucket
        if (healthy && low && expectedLowPercent) {
          auto maxBucketId = healthy + low;
          CO_ASSERT_EQ(bucketMap.rbegin()->first, maxBucketId - 1);

          // should balance
          size_t healthyAllocated{0}, lowAllocated{0};
          for (auto [id, cnt] : bucketMap) {
            if (id < (size_t)healthy) {
              healthyAllocated += cnt;
            } else if (id < (size_t)healthy + low) {
              lowAllocated += cnt;
            } else {
              CO_ASSERT_FALSE(true);
            }
          }
          auto lowPercent = (double)lowAllocated / (healthyAllocated + lowAllocated);
          fmt::println("p2c {}, arg {}, healthy {}, low {}, lowPercent {} {}",
                       p2c,
                       arg,
                       healthy,
                       low,
                       lowPercent,
                       expectedLowPercent);
          CO_ASSERT_GE(lowPercent, expectedLowPercent * 0.8) << fmt::format("actual {}, expected {}, {} {}",
                                                                            lowPercent,
                                                                            expectedLowPercent,
                                                                            lowAllocated,
                                                                            healthyAllocated);
          CO_ASSERT_LE(lowPercent, expectedLowPercent * 1.2) << fmt::format("actual {}, expected {}, {} {}",
                                                                            lowPercent,
                                                                            expectedLowPercent,
                                                                            lowAllocated,
                                                                            healthyAllocated);
        } else {
          auto maxBucketId = healthy ? healthy : (low ? low : emergency);
          CO_ASSERT_EQ(bucketMap.rbegin()->first, maxBucketId - 1)
              << fmt::format("{} {} p2c {} arg {} {}", healthy, low, p2c, arg, bucketMap.begin()->first);

          // should balance
          size_t min = chainMap.begin()->second, max = chainMap.begin()->second;
          for (auto [id, cnt] : chainMap) {
            (void)id;
            min = std::min(cnt, min);
            max = std::max(cnt, max);
          }
          CO_ASSERT_EQ(chainMap.size(), maxBucketId * bucketSize);
          CO_ASSERT_GE(min * 1.15, max);
        }
      }
    }

    // single bucket
    allocConfig.set_bucket_size(chainToTargets.size());
    std::this_thread::sleep_for(1_s);

    // set last target to low, bucket status should be low
    {
      std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
      auto rsp = storage::SpaceInfoRsp{.spaceInfos = {spaceInfo, spaceInfo, spaceInfo}};
      rsp.spaceInfos[0].targetIds = getTargetIds(0, chainToTargets.size() - 1);
      rsp.spaceInfos[1].targetIds = getTargetIds(chainToTargets.size() - 1, 1);
      rsp.spaceInfos[1].free = 0.15 * diskSize;
      spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
      *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
      std::this_thread::sleep_for(1_s);
    }

    {
      auto state = alloc.state_.lock();
      CO_ASSERT_EQ(state->size(), 1);
      CO_ASSERT_EQ(state->begin()->second->buckets.size(), 1);
      CO_ASSERT_EQ(state->begin()->second->buckets.begin()->status, BalancedChainAllocator::BucketStatus::Low);
    }

    // after timeout, bucket status should be emergency
    allocConfig.set_ignore_chain_after(1_s);
    *storage->spaceInfoRspMap_.wlock() = {};
    std::this_thread::sleep_for(2_s);

    {
      auto state = alloc.state_.lock();
      CO_ASSERT_EQ(state->size(), 1);
      CO_ASSERT_EQ(state->begin()->second->buckets.size(), 1);
      CO_ASSERT_EQ(state->begin()->second->buckets.begin()->status, BalancedChainAllocator::BucketStatus::Emergency);
    }

    co_return;
  }());
}

TYPED_TEST(TestBalancedChainAllocator, backupTargetFiltering) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto diskSize = 10ull << 40;

    // CR params
    constexpr size_t crChains = 4;
    constexpr uint32_t crGroupSize = 4;
    constexpr uint32_t dataFrags = 4;
    constexpr uint32_t parityFrags = 1;
    constexpr uint32_t ecGroupSize = dataFrags + parityFrags;          // 5
    constexpr size_t ecChains = crChains / crGroupSize * ecGroupSize;  // 5

    MockCluster::Config config;
    config.chain_tables(0).set_num_chains(crChains);
    auto &allocConfig = config.mock_meta().balanced_chain_allocator();
    allocConfig.set_query_disk_interval(50_ms);
    allocConfig.set_update_state_interval(1_h);
    allocConfig.set_emergency_threshold(0.9);
    allocConfig.set_low_threshold(0.8);
    allocConfig.set_expected_disk_capacity(diskSize);

    auto cluster = this->createMockCluster(config);
    auto mgmtd = cluster.mgmtdClient();
    auto storage =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster.meta().getStorageClientSharedPtr());
    CO_ASSERT_TRUE(storage != nullptr);

    // Add EC chain table
    const auto ecTableId = flat::ChainTableId(10);
    mgmtd->addChainTable(ecTableId, ecChains, 1);

    // Add CrEcMapping: CR table 1 -> EC table 10
    {
      auto next = mgmtd->cloneRoutingInfo();
      auto raw = next->raw();
      flat::CrEcMappingInfo mapping;
      mapping.crEcMappingId = flat::CrEcMappingId(1);
      mapping.crChainTableId = flat::ChainTableId(1);
      mapping.crChainTableVersion = flat::ChainTableVersion(1);
      mapping.ecChainTableId = ecTableId;
      mapping.ecChainTableVersion = flat::ChainTableVersion(1);
      mapping.crGroupSize = crGroupSize;
      mapping.encodingArgs.dataFragments = dataFrags;
      mapping.encodingArgs.parityFragments = parityFrags;
      raw->crEcMappings[mapping.crEcMappingId] = mapping;
      mgmtd->setRoutingInfo(next);
    }

    // Collect all CR and EC target IDs
    auto routing = mgmtd->getRoutingInfo();
    auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
    std::vector<flat::NodeId> nodeIds;
    for (auto &node : nodes) {
      nodeIds.push_back(node.app.nodeId);
    }

    auto crTargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < crChains; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{flat::ChainTableId(1), flat::ChainTableVersion{0}, idx + 1});
      for (auto target : chain->targets) {
        crTargetIds.push_back(target.targetId);
      }
    }

    auto ecTargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < ecChains; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{ecTableId, flat::ChainTableVersion{0}, idx + 1});
      for (auto target : chain->targets) {
        ecTargetIds.push_back(target.targetId);
      }
    }

    const auto healthySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.7),  // 30% used
        .available = (size_t)(diskSize * 0.7),
        .targetIds = {},
        .manufacturer = "intel",
    };
    const auto emergencySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.05),  // 95% used
        .available = (size_t)(diskSize * 0.05),
        .targetIds = {},
        .manufacturer = "intel",
    };

    auto setSpace = [&](const storage::SpaceInfo &cr, const storage::SpaceInfo &ec) {
      std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
      auto rsp = storage::SpaceInfoRsp{.spaceInfos = {cr, ec}};
      rsp.spaceInfos[0].targetIds = crTargetIds;
      rsp.spaceInfos[1].targetIds = ecTargetIds;
      spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
      *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
    };

    // Initialize with CR healthy, EC healthy
    setSpace(healthySpace, healthySpace);

    allocConfig.set_enable(true);
    allocConfig.set_chain_table(flat::ChainTableId{1});
    allocConfig.set_bucket_size(crChains);
    allocConfig.set_stripe_size(crGroupSize);

    allocConfig.set_space_mode("both");
    constexpr uint64_t minBackup = 10000000000000ull;
    constexpr uint64_t maxBackup = 20000000000000ull;
    const std::vector<flat::TargetId> boundaryTargets = {flat::TargetId(minBackup - 1),
                                                         flat::TargetId(minBackup),
                                                         flat::TargetId(maxBackup - 1),
                                                         flat::TargetId(maxBackup)};
    {
      auto next = mgmtd->cloneRoutingInfo();
      auto raw = next->raw();
      auto original = *raw->getTarget(ecTargetIds.front());
      auto &chain = raw->chains.at(original.chainId);
      for (auto id : boundaryTargets) {
        auto target = original;
        target.targetId = id;
        raw->targets[id] = target;
        auto member = chain.targets.front();
        member.targetId = id;
        chain.targets.push_back(member);
      }
      mgmtd->setRoutingInfo(next);
    }

    auto report = [&](std::vector<flat::TargetId> backupIds, bool normalFull = false) {
      setSpace(healthySpace, normalFull ? emergencySpace : healthySpace);
      auto guard = storage->spaceInfoRspMap_.wlock();
      auto backup = emergencySpace;
      backup.targetIds = std::move(backupIds);
      guard->at(nodeIds.front())->spaceInfos.push_back(std::move(backup));
    };
    BalancedChainAllocator alloc(mgmtd, storage, allocConfig);
    auto status = [&]() {
      auto state = alloc.state_.lock();
      EXPECT_EQ(state->size(), 1);
      return state->begin()->second->buckets.front().status;
    };

    // Empty by default: a full backup already in an EC chain still affects the bucket.
    CO_ASSERT_FALSE(allocConfig.min_resync_target_id().has_value());
    CO_ASSERT_FALSE(allocConfig.max_resync_target_id().has_value());
    report({flat::TargetId(minBackup)});
    co_await alloc.update();
    CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Emergency);

    // Enable while the backup disk stops reporting: purge its cached sample and
    // rebuild immediately despite the one-hour state update interval.
    report({});
    CO_ASSERT_OK(allocConfig.atomicallyUpdate(
        std::string_view("min_resync_target_id = 10000000000000\nmax_resync_target_id = 20000000000000"),
        true));
    co_await alloc.update();
    CO_ASSERT_FALSE(alloc.targetSpaceMap_.contains(flat::TargetId(minBackup)));
    CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Healthy);

    // Fresh full backup samples cannot affect either EC-aware space mode.
    report({flat::TargetId(minBackup), flat::TargetId(maxBackup - 1)});
    for (const auto *mode : {"both", "ec_only"}) {
      allocConfig.set_space_mode(mode);
      alloc.lastUpdate_ = SteadyTime{};
      co_await alloc.update();
      CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Healthy);
    }

    // Left boundary included, right boundary excluded; ordinary IDs remain visible.
    report(boundaryTargets);
    co_await alloc.update();
    CO_ASSERT_TRUE(alloc.targetSpaceMap_.contains(flat::TargetId(minBackup - 1)));
    CO_ASSERT_FALSE(alloc.targetSpaceMap_.contains(flat::TargetId(minBackup)));
    CO_ASSERT_FALSE(alloc.targetSpaceMap_.contains(flat::TargetId(maxBackup - 1)));
    CO_ASSERT_TRUE(alloc.targetSpaceMap_.contains(flat::TargetId(maxBackup)));

    // Widening the range removes previously retained full targets from the cache.
    report({});
    allocConfig.set_min_resync_target_id(minBackup - 1);
    allocConfig.set_max_resync_target_id(maxBackup + 1);
    co_await alloc.update();
    CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Healthy);
    for (auto id : boundaryTargets) {
      CO_ASSERT_FALSE(alloc.targetSpaceMap_.contains(id));
    }

    // Missing, equal, and reversed bounds are all an absent rule. Switching from
    // a valid rule to any of them restores fresh samples and rebuilds immediately.
    const std::vector<std::pair<std::optional<uint64_t>, std::optional<uint64_t>>> inactiveRanges = {
        {std::nullopt, std::nullopt},
        {minBackup, std::nullopt},
        {std::nullopt, maxBackup},
        {minBackup, minBackup},
        {maxBackup, minBackup}};
    report({flat::TargetId(minBackup)});
    for (const auto &range : inactiveRanges) {
      allocConfig.set_min_resync_target_id(minBackup);
      allocConfig.set_max_resync_target_id(maxBackup);
      co_await alloc.update();
      CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Healthy);
      CO_ASSERT_FALSE(alloc.targetSpaceMap_.contains(flat::TargetId(minBackup)));

      allocConfig.set_min_resync_target_id(range.first);
      allocConfig.set_max_resync_target_id(range.second);
      co_await alloc.update();
      CO_ASSERT_FALSE(alloc.lastBackupTargetIdRange_.has_value());
      CO_ASSERT_TRUE(alloc.targetSpaceMap_.contains(flat::TargetId(minBackup)));
      CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Emergency);
    }

    // Filtering must not hide a full normal EC target.
    allocConfig.set_min_resync_target_id(minBackup);
    allocConfig.set_max_resync_target_id(maxBackup);
    report({flat::TargetId(minBackup)}, true);
    co_await alloc.update();
    CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Emergency);

    // Removing all entries and restoring them must rebuild within the interval,
    // even when the backup ID range has not changed.
    allocConfig.set_chain_table(flat::ChainTableId{});
    co_await alloc.update();
    CO_ASSERT_TRUE(alloc.state_.lock()->empty());
    CO_ASSERT_TRUE(alloc.attemptedKeys_.empty());
    allocConfig.set_chain_table(flat::ChainTableId{1});
    co_await alloc.update();
    CO_ASSERT_EQ(status(), BalancedChainAllocator::BucketStatus::Emergency);
  }());
}

TEST(BalancedChainAllocatorConfig, backupTargetIdRange) {
  BalancedChainAllocator::Config config;
  EXPECT_FALSE(config.min_resync_target_id().has_value());
  EXPECT_FALSE(config.max_resync_target_id().has_value());
  for (const auto *value : {"min_resync_target_id = 100",
                            "max_resync_target_id = 200",
                            "min_resync_target_id = 100\nmax_resync_target_id = 100",
                            "min_resync_target_id = 200\nmax_resync_target_id = 100"}) {
    BalancedChainAllocator::Config candidate;
    EXPECT_TRUE(candidate.atomicallyUpdate(std::string_view(value), true));
    EXPECT_TRUE(candidate.validate());
  }
  // CLI/env batches apply fields one at a time. Partial intermediate ranges must
  // not reject configuration loading, including file + CLI split bounds.
  ASSERT_TRUE(
      config.update(std::vector<config::KeyValue>{{"min_resync_target_id", "100"}, {"max_resync_target_id", "200"}},
                    false));
  EXPECT_EQ(config.min_resync_target_id(), 100);
  EXPECT_EQ(config.max_resync_target_id(), 200);
  BalancedChainAllocator::Config split;
  ASSERT_TRUE(split.atomicallyUpdate(std::string_view("min_resync_target_id = 100"), false));
  ASSERT_TRUE(split.update(std::vector<config::KeyValue>{{"max_resync_target_id", "200"}}, false));
  EXPECT_EQ(split.min_resync_target_id(), 100);
  EXPECT_EQ(split.max_resync_target_id(), 200);
}

TYPED_TEST(TestBalancedChainAllocator, ecSpaceMode) {
  CPUExecutorGroup exec(1, "exec");
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto diskSize = 10ull << 40;

    // CR params
    constexpr size_t crChains = 128;
    constexpr uint32_t crGroupSize = 4;
    constexpr uint32_t dataFrags = 4;
    constexpr uint32_t parityFrags = 1;
    constexpr uint32_t ecGroupSize = dataFrags + parityFrags;          // 5
    constexpr size_t ecChains = crChains / crGroupSize * ecGroupSize;  // 160

    MockCluster::Config config;
    config.chain_tables(0).set_num_chains(crChains);
    auto &allocConfig = config.mock_meta().balanced_chain_allocator();
    allocConfig.set_query_disk_interval(50_ms);
    allocConfig.set_update_state_interval(100_ms);
    allocConfig.set_emergency_threshold(0.9);
    allocConfig.set_low_threshold(0.8);
    allocConfig.set_expected_disk_capacity(diskSize);

    auto cluster = this->createMockCluster(config);
    auto mgmtd = cluster.mgmtdClient();
    auto storage =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster.meta().getStorageClientSharedPtr());
    CO_ASSERT_TRUE(storage != nullptr);

    // Add EC chain table
    const auto ecTableId = flat::ChainTableId(10);
    mgmtd->addChainTable(ecTableId, ecChains, 1);

    // Add CrEcMapping: CR table 1 -> EC table 10
    {
      auto next = mgmtd->cloneRoutingInfo();
      auto raw = next->raw();
      flat::CrEcMappingInfo mapping;
      mapping.crEcMappingId = flat::CrEcMappingId(1);
      mapping.crChainTableId = flat::ChainTableId(1);
      mapping.crChainTableVersion = flat::ChainTableVersion(1);
      mapping.ecChainTableId = ecTableId;
      mapping.ecChainTableVersion = flat::ChainTableVersion(1);
      mapping.crGroupSize = crGroupSize;
      mapping.encodingArgs.dataFragments = dataFrags;
      mapping.encodingArgs.parityFragments = parityFrags;
      raw->crEcMappings[mapping.crEcMappingId] = mapping;
      mgmtd->setRoutingInfo(next);
    }

    // Collect all CR and EC target IDs
    auto routing = mgmtd->getRoutingInfo();
    auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
    std::vector<flat::NodeId> nodeIds;
    for (auto &node : nodes) {
      nodeIds.push_back(node.app.nodeId);
    }

    auto crTargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < crChains; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{flat::ChainTableId(1), flat::ChainTableVersion{0}, idx + 1});
      for (auto target : chain->targets) {
        crTargetIds.push_back(target.targetId);
      }
    }

    auto ecTargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < ecChains; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{ecTableId, flat::ChainTableVersion{0}, idx + 1});
      for (auto target : chain->targets) {
        ecTargetIds.push_back(target.targetId);
      }
    }

    const auto healthySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.7),  // 30% used
        .available = (size_t)(diskSize * 0.7),
        .targetIds = {},
        .manufacturer = "intel",
    };
    const auto lowSpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.15),  // 85% used
        .available = (size_t)(diskSize * 0.15),
        .targetIds = {},
        .manufacturer = "intel",
    };
    const auto emergencySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.05),  // 95% used
        .available = (size_t)(diskSize * 0.05),
        .targetIds = {},
        .manufacturer = "intel",
    };

    auto setSpace = [&](const storage::SpaceInfo &cr, const storage::SpaceInfo &ec) {
      std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
      auto rsp = storage::SpaceInfoRsp{.spaceInfos = {cr, ec}};
      rsp.spaceInfos[0].targetIds = crTargetIds;
      rsp.spaceInfos[1].targetIds = ecTargetIds;
      spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
      *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
    };

    // Initialize with CR healthy, EC healthy
    setSpace(healthySpace, healthySpace);

    allocConfig.set_enable(true);
    allocConfig.set_chain_table(flat::ChainTableId{1});
    allocConfig.set_bucket_size(crChains);
    allocConfig.set_stripe_size(crGroupSize);

    BalancedChainAllocator alloc(mgmtd, storage, allocConfig);
    alloc.start(exec);
    SCOPE_EXIT { alloc.stopAndJoin(); };
    std::this_thread::sleep_for(1_s);

    auto getBucketStatus = [&]() -> BalancedChainAllocator::BucketStatus {
      auto state = alloc.state_.lock();
      EXPECT_EQ(state->size(), 1);
      EXPECT_EQ(state->begin()->second->buckets.size(), 1);
      return state->begin()->second->buckets.begin()->status;
    };

    // Test 1: cr_only ignores EC space — CR healthy, EC emergency → bucket Healthy
    allocConfig.set_space_mode("cr_only");
    setSpace(healthySpace, emergencySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Healthy);

    // Test 2: both mode, EC emergency overrides CR healthy → bucket Emergency
    allocConfig.set_space_mode("both");
    setSpace(healthySpace, emergencySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Emergency);

    // Test 3: both mode, CR emergency, EC healthy → bucket Emergency (max of both)
    setSpace(emergencySpace, healthySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Emergency);

    // Test 4: both mode, both healthy → bucket Healthy
    setSpace(healthySpace, healthySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Healthy);

    // Test 5: ec_only, EC emergency → bucket Emergency
    allocConfig.set_space_mode("ec_only");
    setSpace(healthySpace, emergencySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Emergency);

    // Test 6: ec_only, EC healthy → bucket Healthy
    setSpace(emergencySpace, healthySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Healthy);

    // Test 7: ec_only with expired EC space info → fallback to CR
    // Set short ignore_chain_after so old EC space info from previous tests expires
    allocConfig.set_ignore_chain_after(1_s);
    {
      std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
      auto rsp = storage::SpaceInfoRsp{.spaceInfos = {emergencySpace}};
      rsp.spaceInfos[0].targetIds = crTargetIds;
      // No EC targets in response → EC space info is stale and will expire
      spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
      *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
    }
    std::this_thread::sleep_for(2_s);
    // Old EC space info expired, fallback to CR which is emergency → bucket Emergency
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Emergency);

    co_return;
  }());
}

TYPED_TEST(TestBalancedChainAllocator, ecMappingPinnedVersion) {
  CPUExecutorGroup exec(1, "exec");
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto diskSize = 10ull << 40;

    constexpr size_t crChains = 8;
    constexpr uint32_t crGroupSize = 4;
    constexpr uint32_t dataFrags = 4;
    constexpr uint32_t parityFrags = 1;
    constexpr uint32_t ecGroupSize = dataFrags + parityFrags;          // 5
    constexpr size_t ecChains = crChains / crGroupSize * ecGroupSize;  // 10

    MockCluster::Config config;
    config.chain_tables(0).set_num_chains(crChains);
    auto &allocConfig = config.mock_meta().balanced_chain_allocator();
    allocConfig.set_query_disk_interval(50_ms);
    allocConfig.set_update_state_interval(100_ms);
    allocConfig.set_emergency_threshold(0.9);
    allocConfig.set_low_threshold(0.8);
    allocConfig.set_expected_disk_capacity(diskSize);

    auto cluster = this->createMockCluster(config);
    auto mgmtd = cluster.mgmtdClient();
    auto storage =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster.meta().getStorageClientSharedPtr());
    CO_ASSERT_TRUE(storage != nullptr);

    const auto crTableId = flat::ChainTableId(1);
    const auto ecTableId = flat::ChainTableId(10);
    mgmtd->addChainTable(ecTableId, ecChains, 1);

    // Add CrEcMapping pinned at CR table version 1, then publish CR table version 2
    // with reversed chain order. EC chains must be resolved from version 1 positions.
    {
      auto next = mgmtd->cloneRoutingInfo();
      auto raw = next->raw();
      flat::CrEcMappingInfo mapping;
      mapping.crEcMappingId = flat::CrEcMappingId(1);
      mapping.crChainTableId = crTableId;
      mapping.crChainTableVersion = flat::ChainTableVersion(1);
      mapping.ecChainTableId = ecTableId;
      mapping.ecChainTableVersion = flat::ChainTableVersion(1);
      mapping.crGroupSize = crGroupSize;
      mapping.encodingArgs.dataFragments = dataFrags;
      mapping.encodingArgs.parityFragments = parityFrags;
      raw->crEcMappings[mapping.crEcMappingId] = mapping;

      auto v2 = raw->chainTables[crTableId][flat::ChainTableVersion(1)];
      v2.chainTableVersion = flat::ChainTableVersion(2);
      std::reverse(v2.chains.begin(), v2.chains.end());
      raw->chainTables[crTableId][flat::ChainTableVersion(2)] = std::move(v2);
      mgmtd->setRoutingInfo(next);
    }

    auto routing = mgmtd->getRoutingInfo();
    auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
    std::vector<flat::NodeId> nodeIds;
    for (auto &node : nodes) {
      nodeIds.push_back(node.app.nodeId);
    }

    auto crTargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < crChains; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{crTableId, flat::ChainTableVersion{1}, idx + 1});
      for (auto target : chain->targets) {
        crTargetIds.push_back(target.targetId);
      }
    }

    // EC group 0 serves CR chains 1-4 (version 1 positions 0-3), EC group 1 serves CR chains 5-8
    auto ecGroup0TargetIds = std::vector<flat::TargetId>();
    auto ecGroup1TargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < ecChains; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{ecTableId, flat::ChainTableVersion{1}, idx + 1});
      auto &targetIds = idx < ecGroupSize ? ecGroup0TargetIds : ecGroup1TargetIds;
      for (auto target : chain->targets) {
        targetIds.push_back(target.targetId);
      }
    }

    const auto healthySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.7),  // 30% used
        .available = (size_t)(diskSize * 0.7),
        .targetIds = {},
        .manufacturer = "intel",
    };
    const auto emergencySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.05),  // 95% used
        .available = (size_t)(diskSize * 0.05),
        .targetIds = {},
        .manufacturer = "intel",
    };

    // CR healthy, EC group 0 emergency, EC group 1 healthy
    {
      std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
      auto rsp = storage::SpaceInfoRsp{.spaceInfos = {healthySpace, emergencySpace, healthySpace}};
      rsp.spaceInfos[0].targetIds = crTargetIds;
      rsp.spaceInfos[1].targetIds = ecGroup0TargetIds;
      rsp.spaceInfos[2].targetIds = ecGroup1TargetIds;
      spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
      *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
    }

    allocConfig.set_enable(true);
    allocConfig.set_chain_table(crTableId);
    allocConfig.set_bucket_size(crGroupSize);  // 2 buckets
    allocConfig.set_stripe_size(crGroupSize);
    allocConfig.set_space_mode("both");

    BalancedChainAllocator alloc(mgmtd, storage, allocConfig);
    alloc.start(exec);
    SCOPE_EXIT { alloc.stopAndJoin(); };
    std::this_thread::sleep_for(1_s);

    // Latest CR table (version 2) is reversed: bucket 0 holds CR chains 8-5, bucket 1 holds
    // CR chains 4-1. By the mapping pinned at version 1, EC group 0 (emergency) belongs to
    // CR chains 1-4, so bucket 1 is Emergency and bucket 0 stays Healthy. Computing the EC
    // group from latest table positions would invert the result.
    {
      auto state = alloc.state_.lock();
      CO_ASSERT_EQ(state->size(), 1);
      auto &st = state->begin()->second;
      CO_ASSERT_EQ(st->tableVersion, flat::ChainTableVersion(2));
      CO_ASSERT_EQ(st->buckets.size(), 2);
      CO_ASSERT_EQ(st->buckets[0].status, BalancedChainAllocator::BucketStatus::Healthy);
      CO_ASSERT_EQ(st->buckets[1].status, BalancedChainAllocator::BucketStatus::Emergency);
    }

    co_return;
  }());
}

TYPED_TEST(TestBalancedChainAllocator, ecPartialMapping) {
  CPUExecutorGroup exec(1, "exec");
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto diskSize = 10ull << 40;

    constexpr size_t crChainsV1 = 8;   // covered by the EC mapping
    constexpr size_t crChainsV2 = 12;  // chains 9-12 have no EC mapping
    constexpr uint32_t crGroupSize = 4;
    constexpr uint32_t dataFrags = 4;
    constexpr uint32_t parityFrags = 1;
    constexpr uint32_t ecGroupSize = dataFrags + parityFrags;            // 5
    constexpr size_t ecChains = crChainsV1 / crGroupSize * ecGroupSize;  // 10

    MockCluster::Config config;
    config.chain_tables(0).set_num_chains(crChainsV1);
    auto &allocConfig = config.mock_meta().balanced_chain_allocator();
    allocConfig.set_query_disk_interval(50_ms);
    allocConfig.set_update_state_interval(100_ms);
    allocConfig.set_emergency_threshold(0.9);
    allocConfig.set_low_threshold(0.8);
    allocConfig.set_expected_disk_capacity(diskSize);

    auto cluster = this->createMockCluster(config);
    auto mgmtd = cluster.mgmtdClient();
    auto storage =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster.meta().getStorageClientSharedPtr());
    CO_ASSERT_TRUE(storage != nullptr);

    const auto crTableId = flat::ChainTableId(1);
    const auto ecTableId = flat::ChainTableId(10);
    mgmtd->addChainTable(ecTableId, ecChains, 1);

    // Mapping pinned at CR table version 1 (8 chains)
    {
      auto next = mgmtd->cloneRoutingInfo();
      auto raw = next->raw();
      flat::CrEcMappingInfo mapping;
      mapping.crEcMappingId = flat::CrEcMappingId(1);
      mapping.crChainTableId = crTableId;
      mapping.crChainTableVersion = flat::ChainTableVersion(1);
      mapping.ecChainTableId = ecTableId;
      mapping.ecChainTableVersion = flat::ChainTableVersion(1);
      mapping.crGroupSize = crGroupSize;
      mapping.encodingArgs.dataFragments = dataFrags;
      mapping.encodingArgs.parityFragments = parityFrags;
      raw->crEcMappings[mapping.crEcMappingId] = mapping;
      mgmtd->setRoutingInfo(next);
    }

    // Expand CR table to version 2 with 12 chains: chains 1-8 keep their IDs and stay
    // covered by the mapping, chains 9-12 are new and have no EC mapping.
    mgmtd->addChainTable(crTableId, crChainsV2, 1);

    auto routing = mgmtd->getRoutingInfo();
    auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
    std::vector<flat::NodeId> nodeIds;
    for (auto &node : nodes) {
      nodeIds.push_back(node.app.nodeId);
    }

    auto mappedCrTargetIds = std::vector<flat::TargetId>();
    auto unmappedCrTargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < crChainsV2; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{crTableId, flat::ChainTableVersion{2}, idx + 1});
      auto &targetIds = idx < crChainsV1 ? mappedCrTargetIds : unmappedCrTargetIds;
      for (auto target : chain->targets) {
        targetIds.push_back(target.targetId);
      }
    }

    auto ecTargetIds = std::vector<flat::TargetId>();
    for (size_t idx = 0; idx < ecChains; idx++) {
      auto chain = routing->raw()->getChain(flat::ChainRef{ecTableId, flat::ChainTableVersion{1}, idx + 1});
      for (auto target : chain->targets) {
        ecTargetIds.push_back(target.targetId);
      }
    }

    const auto healthySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.7),  // 30% used
        .available = (size_t)(diskSize * 0.7),
        .targetIds = {},
        .manufacturer = "intel",
    };
    const auto emergencySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.05),  // 95% used
        .available = (size_t)(diskSize * 0.05),
        .targetIds = {},
        .manufacturer = "intel",
    };

    auto setSpace =
        [&](const storage::SpaceInfo &mappedCr, const storage::SpaceInfo &unmappedCr, const storage::SpaceInfo &ec) {
          std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
          auto rsp = storage::SpaceInfoRsp{.spaceInfos = {mappedCr, unmappedCr, ec}};
          rsp.spaceInfos[0].targetIds = mappedCrTargetIds;
          rsp.spaceInfos[1].targetIds = unmappedCrTargetIds;
          rsp.spaceInfos[2].targetIds = ecTargetIds;
          spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
          *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
        };

    setSpace(healthySpace, healthySpace, healthySpace);

    allocConfig.set_enable(true);
    allocConfig.set_chain_table(crTableId);
    allocConfig.set_bucket_size(crChainsV2);  // single bucket with mapped + unmapped chains
    allocConfig.set_stripe_size(crGroupSize);
    allocConfig.set_space_mode("ec_only");

    BalancedChainAllocator alloc(mgmtd, storage, allocConfig);
    alloc.start(exec);
    SCOPE_EXIT { alloc.stopAndJoin(); };
    std::this_thread::sleep_for(1_s);

    auto getBucketStatus = [&]() -> BalancedChainAllocator::BucketStatus {
      auto state = alloc.state_.lock();
      EXPECT_EQ(state->size(), 1);
      EXPECT_EQ(state->begin()->second->buckets.size(), 1);
      return state->begin()->second->buckets.begin()->status;
    };

    // All healthy → bucket Healthy
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Healthy);

    // Unmapped CR chains emergency, EC healthy: data on unmapped chains stays on CR,
    // so their CR space must be counted even in ec_only mode → bucket Emergency
    setSpace(healthySpace, emergencySpace, healthySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Emergency);

    // Mapped CR chains emergency, EC and unmapped CR healthy: ec_only ignores CR space
    // of mapped chains → bucket Healthy
    setSpace(emergencySpace, healthySpace, healthySpace);
    std::this_thread::sleep_for(1_s);
    CO_ASSERT_EQ(getBucketStatus(), BalancedChainAllocator::BucketStatus::Healthy);

    co_return;
  }());
}

TYPED_TEST(TestBalancedChainAllocator, multiTables) {
  CPUExecutorGroup exec(1, "exec");
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto diskSize = 10ull << 40;

    constexpr size_t table1Chains = 64;  // bucket 16 -> 4 buckets
    constexpr size_t table2Chains = 32;  // bucket 16 -> 2 buckets

    MockCluster::Config config;
    config.chain_tables(0).set_num_chains(table1Chains);
    auto &allocConfig = config.mock_meta().balanced_chain_allocator();
    allocConfig.set_query_disk_interval(50_ms);
    allocConfig.set_update_state_interval(100_ms);
    allocConfig.set_emergency_threshold(0.9);
    allocConfig.set_low_threshold(0.8);
    allocConfig.set_expected_disk_capacity(diskSize);

    auto cluster = this->createMockCluster(config);
    auto mgmtd = cluster.mgmtdClient();
    auto storage =
        std::dynamic_pointer_cast<storage::client::StorageClientInMem>(cluster.meta().getStorageClientSharedPtr());
    CO_ASSERT_TRUE(storage != nullptr);

    const auto table1 = flat::ChainTableId(1);
    const auto table2 = flat::ChainTableId(10);
    mgmtd->addChainTable(table2, table2Chains, 1);

    auto routing = mgmtd->getRoutingInfo();
    auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
    std::vector<flat::NodeId> nodeIds;
    for (auto &node : nodes) {
      nodeIds.push_back(node.app.nodeId);
    }

    auto collectTargets = [&](flat::ChainTableId tableId, size_t begin, size_t end) {
      std::vector<flat::TargetId> targetIds;
      for (size_t idx = begin; idx < end; idx++) {
        auto chain = routing->raw()->getChain(flat::ChainRef{tableId, flat::ChainTableVersion{1}, idx + 1});
        for (auto target : chain->targets) {
          targetIds.push_back(target.targetId);
        }
      }
      return targetIds;
    };

    const auto healthySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.7),  // 30% used
        .available = (size_t)(diskSize * 0.7),
        .targetIds = {},
        .manufacturer = "intel",
    };
    const auto emergencySpace = storage::SpaceInfo{
        .path = "/path/to/data",
        .capacity = diskSize,
        .free = (size_t)(diskSize * 0.05),  // 95% used
        .available = (size_t)(diskSize * 0.05),
        .targetIds = {},
        .manufacturer = "intel",
    };

    // table1: chains 1-48 healthy, chains 49-64 (bucket 3) emergency
    // table2: chains 1-16 healthy, chains 17-32 (bucket 1) emergency
    {
      std::map<flat::NodeId, Result<storage::SpaceInfoRsp>> spaceInfoMap;
      auto rsp = storage::SpaceInfoRsp{.spaceInfos = {healthySpace, emergencySpace, healthySpace, emergencySpace}};
      rsp.spaceInfos[0].targetIds = collectTargets(table1, 0, 48);
      rsp.spaceInfos[1].targetIds = collectTargets(table1, 48, table1Chains);
      rsp.spaceInfos[2].targetIds = collectTargets(table2, 0, 16);
      rsp.spaceInfos[3].targetIds = collectTargets(table2, 16, table2Chains);
      spaceInfoMap.insert({nodeIds[0], Result<storage::SpaceInfoRsp>(rsp)});
      *storage->spaceInfoRspMap_.wlock() = spaceInfoMap;
    }

    allocConfig.set_enable(true);
    allocConfig.set_chain_table(table1);
    allocConfig.set_bucket_size(16);
    allocConfig.set_stripe_size(8);
    // extra entry on another table
    allocConfig.extra_tables(0).set_name("t2");
    allocConfig.extra_tables(0).set_chain_table(table2);
    allocConfig.extra_tables(0).set_bucket_size(16);
    allocConfig.extra_tables(0).set_stripe_size(16);
    // extra entry on the same table with another stripe size
    allocConfig.extra_tables(1).set_name("t1s16");
    allocConfig.extra_tables(1).set_chain_table(table1);
    allocConfig.extra_tables(1).set_bucket_size(16);
    allocConfig.extra_tables(1).set_stripe_size(16);
    // invalid entry: empty name, should be skipped
    allocConfig.extra_tables(2).set_chain_table(table2);
    allocConfig.extra_tables(2).set_bucket_size(16);
    allocConfig.extra_tables(2).set_stripe_size(8);
    allocConfig.set_extra_tables_length(3);

    BalancedChainAllocator alloc(mgmtd, storage, allocConfig);
    alloc.start(exec);
    SCOPE_EXIT { alloc.stopAndJoin(); };
    std::this_thread::sleep_for(1_s);

    // default + t2 + t1s16 states built, empty name entry skipped
    {
      auto state = alloc.state_.lock();
      CO_ASSERT_EQ(state->size(), 3);
      CO_ASSERT_TRUE(state->contains({table1, 8}));
      CO_ASSERT_TRUE(state->contains({table1, 16}));
      CO_ASSERT_TRUE(state->contains({table2, 16}));
      CO_ASSERT_FALSE(state->contains({table2, 8}));
      CO_ASSERT_EQ(state->at({table1, 8})->name, "");
      CO_ASSERT_EQ(state->at({table1, 16})->name, "t1s16");
      CO_ASSERT_EQ(state->at({table2, 16})->name, "t2");
      CO_ASSERT_EQ(state->at({table1, 8})->buckets.size(), 4);
      CO_ASSERT_EQ(state->at({table2, 16})->buckets.size(), 2);
    }

    // default entry: table1 stripe 8, emergency bucket 3 (chains 49-64) must be avoided
    for (int i = 0; i < 200; i++) {
      auto empty = Layout::newEmpty(table1, 512 << 10, 8);
      CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
      CO_ASSERT_TRUE(empty.valid(false));
      auto range = std::get<Layout::ChainRange>(empty.chains);
      CO_ASSERT_EQ((range.baseIndex - 1) % 8, 0);
      CO_ASSERT_LE(range.baseIndex + 8 - 1, 48);
    }

    // t1s16 entry: same table, stripe 16, also avoids bucket 3
    for (int i = 0; i < 200; i++) {
      auto empty = Layout::newEmpty(table1, 512 << 10, 16);
      CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
      CO_ASSERT_TRUE(empty.valid(false));
      auto range = std::get<Layout::ChainRange>(empty.chains);
      CO_ASSERT_EQ((range.baseIndex - 1) % 16, 0);
      CO_ASSERT_LE(range.baseIndex + 16 - 1, 48);
    }

    // t2 entry: table2 stripe 16, only bucket 0 is healthy -> always chain 1
    for (int i = 0; i < 200; i++) {
      auto empty = Layout::newEmpty(table2, 512 << 10, 16);
      CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
      CO_ASSERT_TRUE(empty.valid(false));
      auto range = std::get<Layout::ChainRange>(empty.chains);
      CO_ASSERT_EQ(range.baseIndex, 1);
    }

    // unconfigured (table, stripe) combination falls back to round robin
    for (int i = 0; i < 100; i++) {
      auto empty = Layout::newEmpty(table2, 512 << 10, 8);
      CO_ASSERT_OK(co_await alloc.allocateChainsForLayout(empty));
      CO_ASSERT_TRUE(empty.valid(false));
    }

    co_return;
  }());
}

class BalancedChainAllocatorSelection : public ::testing::Test {
 protected:
  using Alloc = BalancedChainAllocator;
  using Status = Alloc::BucketStatus;
  Alloc::Config config;

  // Each bucket holds the single chain at index id + 1.
  static void add(Alloc::State &state, double usage, Status status) {
    auto &pool = status == Status::Healthy ? state.healthy : status == Status::Low ? state.low : state.emergency;
    const auto index = state.buckets.size();
    state.buckets
        .emplace_back(index, flat::ChainTableId(1), flat::ChainTableVersion(1), index + 1, 1, 1, usage, status);
    pool.items.push_back(index);
  }
  static Alloc::State makeState(std::initializer_list<double> usages, Status status) {
    Alloc::State state{.name = "",
                       .tableId = flat::ChainTableId(1),
                       .tableVersion = flat::ChainTableVersion(1),
                       .bucketSize = 1,
                       .stripeSize = 1,
                       .buckets = {},
                       .healthy = std::vector<size_t>{},
                       .low = std::vector<size_t>{},
                       .emergency = std::vector<size_t>{}};
    for (auto usage : usages) add(state, usage, status);
    return state;
  }
  bool pick(Alloc::State &state, size_t &bucket) {
    size_t chainStart = 0;
    if (!state.allocate(bucket, chainStart, config)) return false;
    EXPECT_EQ(chainStart, bucket + 1);
    return true;
  }
  std::vector<double> distribution(Alloc::State &state, size_t samples = 6000) {
    std::vector<double> counts(state.buckets.size());
    for (size_t i = 0; i < samples; ++i) {
      size_t bucket = 0;
      EXPECT_TRUE(pick(state, bucket));
      counts[bucket] += 1.0 / samples;
    }
    return counts;
  }
};

TEST_F(BalancedChainAllocatorSelection, emergencyIsUsedOnlyWithoutHealthyOrLow) {
  for (const auto *strategy : {"weighted", "p2c"}) {
    config.set_selection_strategy(strategy);
    auto state = makeState({.5}, Status::Healthy);
    add(state, .92, Status::Low);
    add(state, .96, Status::Emergency);
    EXPECT_EQ(distribution(state)[2], 0);
  }
}

TEST_F(BalancedChainAllocatorSelection, emergencyUsesP2C) {
  for (const auto *strategy : {"weighted", "p2c"}) {
    config.set_selection_strategy(strategy);
    config.set_p2c_preference_fraction(1.0);
    // Two distinct choices out of three: the fullest never wins, the emptiest wins two thirds.
    auto three = makeState({.96, .98, .998}, Status::Emergency);
    auto counts = distribution(three);
    EXPECT_EQ(counts[2], 0);
    EXPECT_NEAR(counts[0], 2.0 / 3, .03);

    config.set_p2c_preference_fraction(.75);
    auto pair = makeState({.96, .99}, Status::Emergency);
    EXPECT_NEAR(distribution(pair)[0], .75, .03);
    auto equal = makeState({.97, .97}, Status::Emergency);
    EXPECT_NEAR(distribution(equal)[0], .5, .03);

    // Near full, the 0.5% tie tolerance shrinks to 5% of the free space.
    config.set_p2c_preference_fraction(1.0);
    auto nearFull = makeState({.998, .999}, Status::Emergency);
    EXPECT_NEAR(distribution(nearFull)[0], 1.0, 1e-9);
  }
  size_t bucket = 7;
  auto single = makeState({.99}, Status::Emergency);
  ASSERT_TRUE(pick(single, bucket));
  EXPECT_EQ(bucket, 0);
  auto empty = makeState({}, Status::Emergency);
  EXPECT_FALSE(pick(empty, bucket));
}

}  // namespace hf3fs::meta::server
