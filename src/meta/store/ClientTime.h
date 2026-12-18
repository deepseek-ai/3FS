#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "common/monitor/MetricTags.h"
#include "common/monitor/Recorder.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::meta::server {

// Only for automatic client clock samples, never explicit utimens values. Older samples are
// legitimate for delayed writes and retries, so only excessive clock lead triggers fallback.
inline UtcTime checkedClientTime(UtcTime sample,
                                 UtcTime now,
                                 Duration maxAhead,
                                 std::string_view source,
                                 Duration resolution = 1_us) {
  auto clientUs = sample.toMicroseconds();
  auto serverUs = now.toMicroseconds();
  if (clientUs <= serverUs) {
    return sample;
  }
  // Unsigned subtraction also handles opposite-sign timestamps without signed overflow.
  uint64_t skew = uint64_t(clientUs) - uint64_t(serverUs);
  if (skew <= uint64_t(maxAhead.asUs().count())) {
    return sample;
  }

  static monitor::CountRecorder fallbacks("meta_server.client_time_fallback");
  static monitor::DistributionRecorder skewSeconds("meta_server.client_time_fallback_skew_seconds");
  monitor::TagSet tags{{monitor::TagKey::kTag, std::string(source)}};
  fallbacks.addSample(1, tags);
  skewSeconds.addSample(double(skew) / 1'000'000, tags);
  return now.castGranularity(resolution);
}

}  // namespace hf3fs::meta::server
