#pragma once

#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/TargetInfo.h"

namespace hf3fs::mgmtd {
/// Wrapper around flat::TargetInfo with mgmtd-internal bookkeeping fields.
/// Timestamps (steadyTs, usedSize) are maintained exclusively in HotData, not here.
class TargetInfo {
 public:
  TargetInfo() = default;
  explicit TargetInfo(flat::TargetInfo info)
      : base_(std::move(info)) {}

  flat::TargetInfo &base() { return base_; }
  const flat::TargetInfo &base() const { return base_; }

  bool locationInitLoaded = false;
  std::optional<flat::NodeId> persistedNodeId;
  std::optional<uint32_t> persistedDiskIndex;

  SteadyTime importantInfoChangedTime = SteadyClock::now();

 private:
  flat::TargetInfo base_;
};
}  // namespace hf3fs::mgmtd
