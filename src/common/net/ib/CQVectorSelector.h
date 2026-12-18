#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace hf3fs::net {

enum class CQVectorStrategy { ZERO, ROUND_ROBIN, PROCESS_RANDOM, INHERIT };

// One selector per process-wide IBDevice, shared by all ports and client/server
// pools. The caller supplies a random starting vector once when opening the device.
// ROUND_ROBIN and PROCESS_RANDOM choose among the candidate vectors; ZERO always
// selects vector 0.
class CQVectorSelector {
 public:
  // Candidate vectors for ROUND_ROBIN and PROCESS_RANDOM, sorted and deduplicated.
  // A non-empty `configured` list takes precedence over skipZero; otherwise all vectors,
  // or 1..n-1 with skipZero (vector 0 when the device has only one). Returns empty when numVectors is
  // invalid or `configured` names a vector the device does not have.
  static std::vector<int> candidates(int numVectors, bool skipZero, const std::vector<uint32_t> &configured = {}) {
    std::vector<int> result;
    if (numVectors <= 0) {
      return result;
    }
    if (!configured.empty()) {
      for (auto vector : configured) {
        if (vector >= static_cast<uint32_t>(numVectors)) {
          return {};
        }
        result.push_back(static_cast<int>(vector));
      }
      std::sort(result.begin(), result.end());
      result.erase(std::unique(result.begin(), result.end()), result.end());
      return result;
    }
    for (int vector = skipZero && numVectors > 1 ? 1 : 0; vector < numVectors; ++vector) {
      result.push_back(vector);
    }
    return result;
  }

  CQVectorSelector(int numVectors, std::vector<int> candidates, uint32_t randomStart)
      : numVectors_(numVectors),
        candidates_(std::move(candidates)),
        randomIndex_(candidates_.empty() ? 0 : randomStart % candidates_.size()),
        next_(randomIndex_) {}

  CQVectorSelector(int numVectors, uint32_t randomStart, bool skipZero = false)
      : CQVectorSelector(numVectors, candidates(numVectors, skipZero), randomStart) {}

  // Device/config validation normally rejects these inputs before CQ creation.
  // Keep failures explicit so no invalid vector is ever passed to libibverbs.
  std::optional<int> select(CQVectorStrategy strategy,
                            CQVectorStrategy globalStrategy = CQVectorStrategy::ROUND_ROBIN) const {
    if (strategy == CQVectorStrategy::INHERIT) {
      strategy = globalStrategy;
    }
    if (numVectors_ <= 0) {
      return std::nullopt;
    }
    switch (strategy) {
      case CQVectorStrategy::ZERO:
        return 0;
      case CQVectorStrategy::ROUND_ROBIN:
        if (candidates_.empty()) {
          return std::nullopt;
        }
        return candidates_[next_.fetch_add(1, std::memory_order_relaxed) % candidates_.size()];
      case CQVectorStrategy::PROCESS_RANDOM:
        if (candidates_.empty()) {
          return std::nullopt;
        }
        return candidates_[randomIndex_];
      case CQVectorStrategy::INHERIT:
        return std::nullopt;
    }
    return std::nullopt;
  }

  // The vector PROCESS_RANDOM selects; also where ROUND_ROBIN starts. -1 without candidates.
  int processRandomVector() const { return candidates_.empty() ? -1 : candidates_[randomIndex_]; }

  const std::vector<int> &candidateVectors() const { return candidates_; }

 private:
  const int numVectors_;
  const std::vector<int> candidates_;
  const size_t randomIndex_;
  mutable std::atomic<uint64_t> next_;
};

}  // namespace hf3fs::net
