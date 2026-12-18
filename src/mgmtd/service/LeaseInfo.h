#pragma once

#include "fbs/mgmtd/MgmtdLeaseInfo.h"

namespace hf3fs::mgmtd {
enum class LeaseChangedReason : uint8_t {
  NOT_CHANGED,
  PREV_NO_LEASE,
  PRIMARY_ID_CHANGED,
  LEASE_START_CHANGED,
  STILL_BOOTSTRAPPING,
};

struct LeaseInfo {
  std::optional<flat::MgmtdLeaseInfo> lease;
  bool bootstrapping = false;

  /// Why `newLease` counts as a change against this (previous) lease state.
  LeaseChangedReason changedReason(const flat::MgmtdLeaseInfo &newLease) const {
    if (!lease.has_value()) return LeaseChangedReason::PREV_NO_LEASE;
    if (lease->primary.nodeId != newLease.primary.nodeId) return LeaseChangedReason::PRIMARY_ID_CHANGED;
    if (lease->leaseStart != newLease.leaseStart) return LeaseChangedReason::LEASE_START_CHANGED;
    if (bootstrapping) return LeaseChangedReason::STILL_BOOTSTRAPPING;
    return LeaseChangedReason::NOT_CHANGED;
  }
};
}  // namespace hf3fs::mgmtd
