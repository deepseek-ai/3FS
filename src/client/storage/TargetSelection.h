#pragma once

#include <folly/Random.h>
#include <mutex>
#include <vector>

#include "common/utils/RobinHood.h"
#include "common/utils/StatusCodeDetails.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

/* Slim routing info */

struct SlimTargetInfo {
  SERDE_STRUCT_FIELD(targetId, TargetId{});
  SERDE_STRUCT_FIELD(nodeId, NodeId{});

 public:
  bool operator==(const SlimTargetInfo &other) const = default;
};

struct SlimChainInfo {
  SERDE_STRUCT_FIELD(chainId, ChainId{});
  SERDE_STRUCT_FIELD(version, ChainVer{});
  SERDE_STRUCT_FIELD(routingInfoVer, flat::RoutingInfoVersion{});
  SERDE_STRUCT_FIELD(totalNumTargets, size_t{});  // total number of targets including non-serving targets
  SERDE_STRUCT_FIELD(servingTargets, std::vector<SlimTargetInfo>{});
};

struct SlimRoutingInfo {
  robin_hood::unordered_map<ChainId, SlimChainInfo> chains;
};

struct CompleteRoutingInfo {
  hf3fs::client::RoutingInfo routingInfo;
  SlimRoutingInfo slimRoutingInfo;
};

enum TargetSelectionMode {
  Default = 0,
  LoadBalance,
  RoundRobin,
  RandomTarget,
  TailTarget,
  HeadTarget,
  ManualMode,
  PreferHead,
  PreferTail,
  EndOfMode
};

class TargetSelectionOptions : public hf3fs::ConfigBase<TargetSelectionOptions> {
  // if mode = Tail/Head, but tail/head is not in the specified traffic zone, the read could fail
  // if mode = LB/RR/Random, only storage targets hosted in the specified traffic zone are selected
  CONFIG_HOT_UPDATED_ITEM(mode, TargetSelectionMode::Default);
  CONFIG_HOT_UPDATED_ITEM(targetIndex, 0U);  // the target chosen by user in ManualMode
  CONFIG_HOT_UPDATED_ITEM(trafficZone, "");
};

// Capture values without copying ConfigBase's per-instance thread-local caches.
struct TargetSelectionSnapshot {
  explicit TargetSelectionSnapshot(const TargetSelectionOptions &options,
                                   TargetSelectionMode defaultMode = TargetSelectionMode::Default)
      : mode(options.mode()),
        targetIndex(options.targetIndex()),
        trafficZone(options.trafficZone()) {
    if (mode == TargetSelectionMode::Default) mode = defaultMode;
  }

  TargetSelectionMode mode;
  uint32_t targetIndex;
  std::string trafficZone;
};

// An instance of each TargetSelectionStrategy implementation is created for each batch read.
class TargetSelectionStrategy {
 public:
  TargetSelectionStrategy(const TargetSelectionSnapshot &options)
      : targetIndex_(options.targetIndex) {}

  virtual ~TargetSelectionStrategy() = default;

  // selectTarget() is called for each read IO in the batch.
  virtual Result<SlimTargetInfo> selectTarget(const ChainId chainId,
                                              const std::vector<SlimTargetInfo> &servingTargets) = 0;

  virtual bool selectAnyTarget() { return false; }

  /// Reset global counters used by LoadBalance and RoundRobin strategies.
  static void resetGlobalState();

  static std::unique_ptr<TargetSelectionStrategy> create(const TargetSelectionSnapshot &options);
  static std::unique_ptr<TargetSelectionStrategy> create(const TargetSelectionOptions &options) {
    return create(TargetSelectionSnapshot(options));
  }

 protected:
  static constexpr size_t kNodeIdKeyedMapExpectedNumElements = 1000;
  uint32_t targetIndex_;
};

}  // namespace hf3fs::storage::client
