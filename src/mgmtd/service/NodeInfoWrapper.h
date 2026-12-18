#pragma once

#include "common/utils/SimpleRingBuffer.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/NodeInfo.h"
#include "fbs/mgmtd/NodeStatusChange.h"

namespace hf3fs::mgmtd {
/// Wrapper around flat::NodeInfo with status change history.
/// Timestamps (steadyTs, lastHeartbeatTs) and hbVersion are maintained
/// exclusively in HotData, not here.
class NodeInfoWrapper {
 public:
  NodeInfoWrapper() = default;
  explicit NodeInfoWrapper(flat::NodeInfo info)
      : base_(std::move(info)) {}

  flat::NodeInfo &base() { return base_; }
  const flat::NodeInfo &base() const { return base_; }

  void recordStatusChange(flat::NodeStatus status, UtcTime now) {
    if (statusChanges_.full()) statusChanges_.pop();
    statusChanges_.push(flat::NodeStatusChange::create(status, now));
  }

  std::vector<flat::NodeStatusChange> getAllStatusChanges() {
    return std::vector<flat::NodeStatusChange>(statusChanges_.begin(), statusChanges_.end());
  }

 private:
  flat::NodeInfo base_;
  static constexpr size_t kStatusChangeCount = 100;
  SimpleRingBuffer<flat::NodeStatusChange> statusChanges_{kStatusChangeCount};
};
}  // namespace hf3fs::mgmtd
