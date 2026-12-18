#include "TargetSelection.h"

#include <folly/AtomicUnorderedMap.h>

namespace hf3fs::storage::client {
namespace {

folly::AtomicUnorderedInsertMap<NodeId, folly::MutableAtom<uint64_t>> numAccumIOs{32_KB};
folly::AtomicUnorderedInsertMap<ChainId, folly::MutableAtom<uint64_t>> nextTargetIndex{1_MB};

}  // namespace

// Try to distribute the read IOs evenly over all storage nodes
class LoadBalanceStrategy : public TargetSelectionStrategy {
 public:
  LoadBalanceStrategy(const TargetSelectionSnapshot &options)
      : TargetSelectionStrategy(options),
        numIOs(kNodeIdKeyedMapExpectedNumElements) {}

  Result<SlimTargetInfo> selectTarget(const ChainId, const std::vector<SlimTargetInfo> &servingTargets) override {
    uint32_t targetIndex = folly::Random::rand32(0, servingTargets.size());
    SlimTargetInfo preferredTarget = servingTargets[targetIndex];
    auto [preferredIt, succ] = numAccumIOs.emplace(preferredTarget.nodeId, 0);

    for (const auto &target : servingTargets) {
      if (numIOs[target.nodeId] < numIOs[preferredTarget.nodeId]) {
        preferredTarget = target;
      } else if (target.nodeId != preferredTarget.nodeId && numIOs[target.nodeId] == numIOs[preferredTarget.nodeId]) {
        auto [currentIt, succ1] = numAccumIOs.emplace(target.nodeId, 0);
        if (currentIt->second.data < preferredIt->second.data) {
          preferredTarget = target;
          std::memcpy(&preferredIt, &currentIt, sizeof(preferredIt));
        }
      }
    }

    numIOs[preferredTarget.nodeId]++;
    preferredIt->second.data++;

    return preferredTarget;
  }

  bool selectAnyTarget() override { return true; }

 private:
  std::unordered_map<NodeId, uint64_t> numIOs;
};

// Select storage targets on the chain in a round-robin fashion
class RoundRobinStrategy : public TargetSelectionStrategy {
 public:
  RoundRobinStrategy(const TargetSelectionSnapshot &options)
      : TargetSelectionStrategy(options) {}

  Result<SlimTargetInfo> selectTarget(const ChainId chainId,
                                      const std::vector<SlimTargetInfo> &servingTargets) override {
    auto [it, succ] = nextTargetIndex.emplace(chainId, 0);
    auto targetIndex = (it->second.data++) % servingTargets.size();
    return servingTargets[targetIndex];
  }

  bool selectAnyTarget() override { return true; }
};

// Select a random storage target on the chain
class RandomTargetStrategy : public TargetSelectionStrategy {
 public:
  RandomTargetStrategy(const TargetSelectionSnapshot &options)
      : TargetSelectionStrategy(options) {}

  Result<SlimTargetInfo> selectTarget(const ChainId, const std::vector<SlimTargetInfo> &servingTargets) override {
    uint32_t targetIndex = folly::Random::rand32(0, servingTargets.size());
    return servingTargets[targetIndex];
  }

  bool selectAnyTarget() override { return true; }
};

// Select the tail target, optionally allowing failover to other targets.
class TailTargetStrategy : public TargetSelectionStrategy {
 public:
  TailTargetStrategy(const TargetSelectionSnapshot &options, bool allowFailover = false)
      : TargetSelectionStrategy(options),
        allowFailover_(allowFailover) {}

  Result<SlimTargetInfo> selectTarget(const ChainId, const std::vector<SlimTargetInfo> &servingTargets) override {
    return servingTargets.back();
  }

  bool selectAnyTarget() override { return allowFailover_; }

 private:
  bool allowFailover_;
};

// Select the head target, optionally allowing failover to other targets.
class HeadTargetStrategy : public TargetSelectionStrategy {
 public:
  HeadTargetStrategy(const TargetSelectionSnapshot &options, bool allowFailover = false)
      : TargetSelectionStrategy(options),
        allowFailover_(allowFailover) {}

  Result<SlimTargetInfo> selectTarget(const ChainId, const std::vector<SlimTargetInfo> &servingTargets) override {
    return servingTargets.front();
  }

  bool selectAnyTarget() override { return allowFailover_; }

 private:
  bool allowFailover_;
};

// Always select the head target
class ManualModeStrategy : public TargetSelectionStrategy {
 public:
  ManualModeStrategy(const TargetSelectionSnapshot &options)
      : TargetSelectionStrategy(options) {}

  Result<SlimTargetInfo> selectTarget(const ChainId, const std::vector<SlimTargetInfo> &servingTargets) override {
    if (targetIndex_ >= servingTargets.size()) {
      XLOGF(CRITICAL, "Target index chosen by user is out of boundary: {} >= {}", targetIndex_, servingTargets.size());
      return makeError(StorageClientCode::kRoutingError);
    }

    return servingTargets[targetIndex_];
  }
};

void TargetSelectionStrategy::resetGlobalState() {
  for (auto &[k, v] : numAccumIOs) {
    v.data = 0;
  }
  for (auto &[k, v] : nextTargetIndex) {
    v.data = 0;
  }
}

std::unique_ptr<TargetSelectionStrategy> TargetSelectionStrategy::create(const TargetSelectionSnapshot &options) {
  switch (options.mode) {
    case TargetSelectionMode::LoadBalance:
      return std::make_unique<LoadBalanceStrategy>(options);

    case TargetSelectionMode::RoundRobin:
      return std::make_unique<RoundRobinStrategy>(options);

    case TargetSelectionMode::RandomTarget:
      return std::make_unique<RandomTargetStrategy>(options);

    case TargetSelectionMode::TailTarget:
      return std::make_unique<TailTargetStrategy>(options);

    case TargetSelectionMode::HeadTarget:
      return std::make_unique<HeadTargetStrategy>(options);

    case TargetSelectionMode::ManualMode:
      return std::make_unique<ManualModeStrategy>(options);

    case TargetSelectionMode::PreferHead:
      return std::make_unique<HeadTargetStrategy>(options, /*allowFailover=*/true);

    case TargetSelectionMode::PreferTail:
      return std::make_unique<TailTargetStrategy>(options, /*allowFailover=*/true);

    default:
      return nullptr;
  }
}

}  // namespace hf3fs::storage::client
