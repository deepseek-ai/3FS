#pragma once

#include <chrono>
#include <cstddef>
#include <folly/sorted_vector_types.h>
#include <string>
#include <utility>
#include <vector>

#include "common/monitor/Sample.h"

namespace hf3fs::monitor {

// One pending INSERT, containing samples for a single ClickHouse table. The
// caller tracks RPC batch boundaries and keeps counters and distributions apart.
class MonitorCollectorBatch {
 public:
  using Clock = std::chrono::steady_clock;

  std::vector<Sample> samples;
  Clock::time_point oldest{};
  size_t bytes = 0;
  size_t rpcBatches = 0;

  size_t bytesAfterAdding(const Sample &sample) const {
    return bytes + additionalBytes(sample, samples.size(), tagKeys_.size(), [this](const std::string &key) {
             return !tagKeys_.contains(key);
           });
  }

  void add(Sample &&sample, Clock::time_point receivedAt) {
    bytes += additionalBytes(sample, samples.size(), tagKeys_.size(), [this](const std::string &key) {
      return tagKeys_.insert(key).second;
    });
    if (samples.empty() || receivedAt < oldest) {
      oldest = receivedAt;
    }
    samples.push_back(std::move(sample));
  }

  void clear() {
    samples.clear();
    tagKeys_.clear();
    oldest = {};
    bytes = 0;
    rpcBatches = 0;
  }

 private:
  static size_t stringBytes(const std::string &value) {
    size_t lengthBytes = 1;
    for (size_t length = value.size(); length >= 128; length >>= 7) {
      ++lengthBytes;
    }
    return lengthBytes + value.size();
  }

  template <typename IsNewTag>
  static size_t additionalBytes(const Sample &sample, size_t rows, size_t tagColumns, IsNewTag &&isNewTag) {
    // Native column payload, excluding block and column metadata: DateTime,
    // Int64 or eight Float64 values, metricName, and one String per tag column.
    size_t result = 4 + (sample.isNumber() ? 8 : 64) + stringBytes(sample.name) + tagColumns;
    for (const auto &[key, value] : sample.tags) {
      if (key.empty()) {
        continue;
      }
      if (isNewTag(key)) {
        // A new column needs an empty String for every preceding row.
        result += rows + stringBytes(value);
      } else {
        // Replace the empty String already counted for this existing column.
        result += stringBytes(value) - 1;
      }
    }
    return result;
  }

  folly::sorted_vector_set<std::string> tagKeys_;
};

}  // namespace hf3fs::monitor
