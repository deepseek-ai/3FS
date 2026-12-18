#pragma once

#include <folly/synchronization/Baton.h>

#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"

namespace hf3fs::mgmtd {
struct MgmtdState;
class MgmtdLeaseExtender {
 public:
  explicit MgmtdLeaseExtender(MgmtdState &state);

  CoTask<void> extend();

  /// Blocks until the first extend round completes (regardless of outcome) or
  /// the timeout expires; returns whether it completed.
  bool waitFirstRound(Duration timeout) { return firstRoundBaton_.try_wait_for(timeout.asUs()); }

 private:
  MgmtdState &state_;
  folly::Baton<> firstRoundBaton_;
};
}  // namespace hf3fs::mgmtd
