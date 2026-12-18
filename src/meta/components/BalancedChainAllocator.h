#pragma once

#include <boost/mpl/vector/vector10.hpp>
#include <cstdlib>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/Utility.h>
#include <folly/dynamic.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "client/storage/StorageClient.h"
#include "common/app/NodeId.h"
#include "common/serde/Serde.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Shuffle.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fmt/core.h"
#include "meta/components/ChainAllocator.h"

namespace hf3fs::meta::server {

class BalancedChainAllocator : public IChainAllocator {
 public:
  static constexpr auto LessThanOne = [](auto v) { return v <= 1.0; };

  struct ExtraTableConfig : ConfigBase<ExtraTableConfig> {
    CONFIG_ITEM(name, std::string(""));  // required, entries with empty name are skipped
    CONFIG_ITEM(chain_table, flat::ChainTableId{});
    CONFIG_ITEM(bucket_size, uint32_t{0});
    CONFIG_ITEM(stripe_size, uint32_t{0});
    CONFIG_ITEM(space_mode, std::string("cr_only"));
  };

  struct Config : ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(enable, false);
    CONFIG_ITEM(chain_table, flat::ChainTableId{});
    CONFIG_ITEM(bucket_size, uint32_t{0});
    CONFIG_ITEM(stripe_size, uint32_t{0});
    // "cr_only": only consider CR chain targets
    // "ec_only": only consider EC chain targets (fallback to CR if no EC mapping)
    // "both": consider both, take max usage
    CONFIG_ITEM(space_mode, std::string("cr_only"));
    CONFIG_OBJ_ARRAY(extra_tables, ExtraTableConfig, 32, [](auto &) { return 0; });
    CONFIG_HOT_UPDATED_ITEM(expected_disk_capacity, 0_GB);
    // Filtering is active only when both bounds are set and min < max.
    // Operators keep valid ranges aligned with the EC worker's [min, max) range.
    CONFIG_HOT_UPDATED_ITEM(min_resync_target_id, std::optional<uint64_t>());
    CONFIG_HOT_UPDATED_ITEM(max_resync_target_id, std::optional<uint64_t>());

    // Disk space state thresholds
    // Space usage states: HEALTHY, LOW, EMERGENCY
    CONFIG_HOT_UPDATED_ITEM(low_threshold, 0.90, LessThanOne);
    CONFIG_HOT_UPDATED_ITEM(emergency_threshold, 0.95, LessThanOne);
    CONFIG_HOT_UPDATED_ITEM(recovery_margin, 0.005);

    // Timer configuration
    CONFIG_HOT_UPDATED_ITEM(query_disk_interval, 5_s);
    CONFIG_HOT_UPDATED_ITEM(update_state_interval, 30_s);
    CONFIG_HOT_UPDATED_ITEM(ignore_chain_after, 15_min);

    // Bucket selection strategy configuration
    // HEALTHY and LOW buckets are preferred. EMERGENCY buckets are only selected
    // when all buckets are in EMERGENCY state, using P2C among them.
    CONFIG_HOT_UPDATED_ITEM(selection_strategy, std::string("weighted"));

    // Weighted strategy configuration
    // LOW buckets receive lower weight. Weight is increased when HEALTHY bucket
    // count falls below threshold.
    CONFIG_HOT_UPDATED_ITEM(weighted_low_bucket_multiplier, 0.2, LessThanOne);
    CONFIG_HOT_UPDATED_ITEM(weighted_min_healthy_ratio, 0.2, LessThanOne);
    CONFIG_HOT_UPDATED_ITEM(weighted_low_bucket_boost_multiplier, 0.5, LessThanOne);

    // P2C (Power of Two Random Choices) strategy configuration
    // Select two buckets, pick randomly if both are healthy,
    // otherwise prefer bucket with higher free space.
    // Both strategies also use these when every bucket is EMERGENCY; the usage
    // difference threshold is then capped at 5% of the emptier bucket's free space.
    CONFIG_HOT_UPDATED_ITEM(p2c_usage_diff_threshold, 0.005, LessThanOne);
    CONFIG_HOT_UPDATED_ITEM(p2c_preference_fraction, 0.75, LessThanOne);

   public:
    std::optional<std::pair<uint64_t, uint64_t>> backupTargetIdRange() const {
      const auto min = min_resync_target_id();
      const auto max = max_resync_target_id();
      if (min && max && *min < *max) return std::make_pair(*min, *max);
      return std::nullopt;
    }

    bool p2c() const { return selection_strategy() == "p2c"; }
    bool useEc() const { return space_mode() == "ec_only" || space_mode() == "both"; }
    bool useCr() const { return space_mode() != "ec_only"; }
  };

  // One (table, bucket, stripe, space_mode) allocation config. The top-level config
  // fields form the implicit default entry (empty name), extra_tables add more.
  struct EntrySpec {
    std::string name;
    flat::ChainTableId tableId;
    uint32_t bucketSize;
    uint32_t stripeSize;
    std::string spaceMode;

    bool useEc() const { return spaceMode == "ec_only" || spaceMode == "both"; }
    bool useCr() const { return spaceMode != "ec_only"; }
    std::string display() const { return name.empty() ? "default" : name; }
  };

  static std::vector<EntrySpec> buildEntries(const Config &config);

  BalancedChainAllocator(std::shared_ptr<ICommonMgmtdClient> mgmtdClient,
                         std::shared_ptr<storage::client::StorageClient> storageClient,
                         const Config &config)
      : IChainAllocator(mgmtdClient),
        config_(config),
        storageClient_(storageClient),
        rrAllocator_(mgmtdClient) {}

  void start(CPUExecutorGroup &exec);
  void stopAndJoin();

  CoTryTask<void> allocateChainsForLayout(Layout &layout) final;

  CoTask<void> update(bool print = false);

 private:
  template <typename>
  FRIEND_TEST(TestBalancedChainAllocator, basic);
  template <typename>
  FRIEND_TEST(TestBalancedChainAllocator, ecSpaceMode);
  template <typename>
  FRIEND_TEST(TestBalancedChainAllocator, backupTargetFiltering);
  template <typename>
  FRIEND_TEST(TestBalancedChainAllocator, ecMappingPinnedVersion);
  template <typename>
  FRIEND_TEST(TestBalancedChainAllocator, ecPartialMapping);
  template <typename>
  FRIEND_TEST(TestBalancedChainAllocator, multiTables);

  friend class BalancedChainAllocatorSelection;

  struct TargetSpace {
    SERDE_STRUCT_FIELD(target, flat::TargetId{});
    SERDE_STRUCT_FIELD(node, flat::NodeId{});
    SERDE_STRUCT_FIELD(hostname, std::string{});
    SERDE_STRUCT_FIELD(pod, std::string{});
    SERDE_STRUCT_FIELD(path, std::string{});
    SERDE_STRUCT_FIELD(capacity, uint64_t{});
    SERDE_STRUCT_FIELD(free, uint64_t{});
    SERDE_STRUCT_FIELD(available, uint64_t{});
    SERDE_STRUCT_FIELD(utctime, UtcTime{});

   public:
    SteadyTime timestamp{};
    double freePercent() const { return capacity ? (double)free / capacity : 0; }
    double usedPercent() const { return 1 - freePercent(); }
  };

  struct ChainSpace {
    flat::ChainId chainId;
    TargetSpace minFreeTarget;
    TargetSpace maxFreeTarget;
    std::map<flat::TargetId, TargetSpace> targets;

    ChainSpace(flat::ChainId chainId, TargetSpace firstTarget)
        : chainId(chainId),
          minFreeTarget(firstTarget),
          maxFreeTarget(firstTarget) {
      targets[firstTarget.target] = firstTarget;
    }

   public:
    void add(flat::TargetId targetId, const TargetSpace &target) {
      targets[targetId] = target;
      if (minFreeTarget.freePercent() > target.freePercent()) {
        minFreeTarget = target;
      }
      if (maxFreeTarget.freePercent() < target.freePercent()) {
        maxFreeTarget = target;
      }
    }
  };

  enum class BucketStatus {
    Healthy,
    Low,
    Emergency,
  };

  struct RoundRobin {
    std::vector<size_t> items;
    size_t counter;

    RoundRobin(size_t nitems) {
      items.resize(nitems);
      std::iota(items.begin(), items.end(), 0);
      hf3fs_shuffle(items, folly::Random::rand64());
      counter = folly::Random::rand64(items.size());
    }

    RoundRobin(std::vector<size_t> items)
        : items(std::move(items)) {
      hf3fs_shuffle(this->items, folly::Random::rand64());
      counter = folly::Random::rand64(this->items.size());
    }

    size_t next() {
      XLOGF_IF(FATAL, items.empty(), "BUG");
      return items[(counter++) % items.size()];
    }
  };

  struct Bucket : folly::MoveOnly {
    size_t id;
    flat::ChainTableId tableId;
    flat::ChainTableVersion tableVersion;
    size_t chainStart;  // base-1
    size_t chainCnts;
    size_t stripeSize;
    double usedPercent;
    BucketStatus status;
    RoundRobin rr;

    Bucket(size_t id,
           flat::ChainTableId tableId,
           flat::ChainTableVersion tableVersion,
           size_t chainStart,
           size_t chainCnts,
           size_t stripeSize,
           double usedPercent,
           BucketStatus status)
        : id(id),
          tableId(tableId),
          tableVersion(tableVersion),
          chainStart(chainStart),
          chainCnts(chainCnts),
          stripeSize(stripeSize),
          usedPercent(usedPercent),
          status(status),
          rr(chainCnts / stripeSize) {
      XLOGF_IF(FATAL, chainCnts % stripeSize != 0, "BUG");
    }

    size_t allocate() { return rr.next() * stripeSize + chainStart; }
  };

  using Buckets = RoundRobin;

  struct State {
    std::string name;
    flat::ChainTableId tableId;
    flat::ChainTableVersion tableVersion;
    uint32_t bucketSize;
    uint32_t stripeSize;
    std::vector<Bucket> buckets;
    Buckets healthy;
    Buckets low;
    Buckets emergency;

    bool allocate(size_t &bucketIdx, size_t &chainStart, const Config &config);

    bool allocateBucket(size_t &bucketIdx, const Config &config);

    bool allocateBucketWeighted(size_t &bucketIdx, double lowBucketWeight);

    bool allocateBucketP2C(size_t &bucketIdx, const Config &config);

    // P2C between two distinct EMERGENCY buckets, used by both strategies when no HEALTHY or LOW bucket exists.
    bool allocateEmergencyP2C(size_t &bucketIdx, const Config &config);
  };

  using StateKey = std::pair<flat::ChainTableId, uint32_t /* stripeSize */>;
  using StateMap = std::map<StateKey, std::unique_ptr<State>>;

  CoTask<std::unordered_map<flat::TargetId, TargetSpace>> querySpace(hf3fs::client::RoutingInfo &routingInfo);

  void filterByDiskCapacity(std::unordered_map<flat::TargetId, TargetSpace> &targetSpaceMap, uint64_t expectedCapacity);

  std::map<flat::ChainId, ChainSpace> groupByChain(std::unordered_map<flat::TargetId, TargetSpace> &targetSpaceMap,
                                                   flat::RoutingInfo &routingInfo,
                                                   const Config &config);

  std::unique_ptr<State> createState(const EntrySpec &entry,
                                     const std::map<flat::ChainId, ChainSpace> &chainSpaceMap,
                                     const Config &config,
                                     flat::RoutingInfo &routingInfo,
                                     bool print);

  const Config &config_;
  std::shared_ptr<storage::client::StorageClient> storageClient_;
  // fallback to round robin allocator
  RoundRobinChainAllocator rrAllocator_;

  std::unique_ptr<BackgroundRunner> bgRunner_;
  std::unordered_map<flat::TargetId, TargetSpace> targetSpaceMap_;
  SteadyTime lastUpdate_;
  std::optional<std::pair<uint64_t, uint64_t>> lastBackupTargetIdRange_;
  // keys attempted in the last rebuild, only accessed by the serialized update loop;
  // keys that failed to build retry at update_state_interval instead of every query
  std::set<StateKey> attemptedKeys_;
  folly::Synchronized<StateMap, std::mutex> state_;
};

}  // namespace hf3fs::meta::server