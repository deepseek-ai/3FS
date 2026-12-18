#pragma once

#include <chrono>
#include <sys/types.h>
#include <vector>

#include "common/monitor/Sample.h"
#include "common/utils/RobinHood.h"

namespace hf3fs::monitor {

struct ThreadCpuBaseline {
  std::chrono::steady_clock::time_point scanTime{};
  robin_hood::unordered_map<pid_t, std::chrono::nanoseconds> cpuTimes;
};

void collectThreadCpuUsage(ThreadCpuBaseline &previous,
                           bool enabled,
                           const TagSet &hostTags,
                           std::vector<Sample> &samples);

}  // namespace hf3fs::monitor
