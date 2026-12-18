#pragma once

#include <atomic>
#include <cstdint>
#include <optional>

#include "common/utils/UtcTime.h"

namespace hf3fs::fuse {

// Per-inode read time and admission to the best-effort atime collector. These
// atomics do not publish other inode data, so relaxed ordering suffices.
class AtimeReportThrottle {
 public:
  // The sampled read time doubles as the throttle: hot reads only load it.
  // One CAS winner records the sample and proceeds to report admission. A loser
  // need not retry; concurrent or out-of-order batches may skip a sample.
  bool recordRead(UtcTime accessedAt, Duration interval) {
    const auto candidate = accessedAt.toMicroseconds();
    auto last = lastReadUs_.load(std::memory_order_relaxed);
    if (candidate <= last || (last != 0 && accessedAt - UtcTime::fromMicroseconds(last) < interval)) {
      return false;
    }
    return lastReadUs_.compare_exchange_strong(last, candidate, std::memory_order_relaxed);
  }

  std::optional<UtcTime> latestRead() const {
    const auto last = lastReadUs_.load(std::memory_order_relaxed);
    return last ? std::optional(UtcTime::fromMicroseconds(last)) : std::nullopt;
  }

  // Discard the saved sample before explicit setattr/utimes.
  void resetRead() { lastReadUs_.store(0, std::memory_order_relaxed); }

  struct ReportClaim {
    int64_t timeUs;
    int64_t previousUs;
  };

  // Reserve before calling the collector so delayed readers cannot bypass the
  // relatime window. Keep the old value so a rejected attempt can be cancelled.
  std::optional<ReportClaim> tryReport(UtcTime accessedAt, Duration threshold) {
    const auto candidate = accessedAt.toMicroseconds();
    auto last = lastReportUs_.load(std::memory_order_relaxed);
    if (candidate <= last || (last != 0 && accessedAt - UtcTime::fromMicroseconds(last) < threshold)) {
      return std::nullopt;
    }
    if (!lastReportUs_.compare_exchange_strong(last, candidate, std::memory_order_relaxed)) {
      return std::nullopt;
    }
    return ReportClaim{candidate, last};
  }

  // Undo only this reservation, preserving any newer report and the read sample.
  // The next sampled read can retry without sending every IO to a full collector.
  void cancelReport(ReportClaim claim) {
    lastReportUs_.compare_exchange_strong(claim.timeUs, claim.previousUs, std::memory_order_relaxed);
  }

 private:
  std::atomic<int64_t> lastReadUs_{0};
  std::atomic<int64_t> lastReportUs_{0};
};

}  // namespace hf3fs::fuse
