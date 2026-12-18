#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::blob_kv {

class Deadline {
 public:
  static Deadline infinite() { return Deadline(SteadyClock::time_point::max()); }

  static Deadline fromTimeout(std::optional<uint64_t> timeout_us) {
    if (!timeout_us) {
      return infinite();
    }
    const auto now = SteadyClock::now();
    const auto maxDeltaUs = std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::time_point::max() - now);
    if (*timeout_us >= static_cast<uint64_t>(maxDeltaUs.count())) {
      return infinite();
    }
    return Deadline(now + std::chrono::microseconds(static_cast<int64_t>(*timeout_us)));
  }

  bool isInfinite() const { return timePoint_ == SteadyClock::time_point::max(); }
  bool expired() const { return !isInfinite() && SteadyClock::now() >= timePoint_; }
  SteadyClock::time_point timePoint() const { return timePoint_; }

  std::optional<Duration> remaining() const {
    if (isInfinite()) {
      return std::nullopt;
    }
    const auto now = SteadyClock::now();
    if (now >= timePoint_) {
      return Duration::zero();
    }
    return Duration(std::chrono::duration_cast<std::chrono::nanoseconds>(timePoint_ - now));
  }

 private:
  explicit Deadline(SteadyClock::time_point timePoint)
      : timePoint_(timePoint) {}

  SteadyClock::time_point timePoint_;
};

inline Status deadlineExceeded(std::string_view nextStep) {
  return Status(StorageClientCode::kTimeout, fmt::format("Blob KV operation deadline expired before {}", nextStep));
}

}  // namespace hf3fs::blob_kv
