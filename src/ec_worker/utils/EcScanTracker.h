#pragma once

#include "common/utils/UtcTime.h"

namespace hf3fs::ec_worker::server {
// Tracks, in memory, up to which timestamp the chunks of a chain have been scanned for EC
// conversion. The progress is not persisted: a restarted worker starts scanning the chain
// from the beginning again.
class EcScanTracker {
 public:
  void updateSuccessTime(const UtcTime &time) {
    if (time > successTime_) {
      successTime_ = time;
    }
  }

  UtcTime getSuccessTime() const { return successTime_; }

 private:
  UtcTime successTime_;
};
}  // namespace hf3fs::ec_worker::server
