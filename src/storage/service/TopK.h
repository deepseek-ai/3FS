#pragma once

#include <algorithm>
#include <atomic>
#include <cstring>
#include <folly/Likely.h>
#include <folly/Random.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/logging/xlog.h>
#include <folly/small_vector.h>
#include <memory>
#include <string>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/MurmurHash3.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage {

// Lock-free top-k read statistics based on a count-min sketch (CMS).
//
// `add()` samples the read and then performs `cms_depth` relaxed fetch_add's on the
// sketch -- no lock, no string formatting, no heap allocation on the hot path, so it is
// safe and cheap to call from IO-path coroutines under high concurrency. `count()` is a
// pure read of the sketch (min over rows, scaled back by the sampling rate) and reflects
// reads of the *current* interval immediately, so hot chunk cache admission no longer
// waits for an interval rollover.
//
// For the periodic top-k log, a key whose estimate crosses the candidate threshold is
// recorded once in a small concurrent map (a rare event: at most once per hot key per
// interval, deduplicated by a lock-free find). `log()` re-estimates all candidates from
// the sketch, prints the top-k, then resets the sketch and the candidate map for the
// next interval. The reset races benignly with concurrent `add()`s: a few samples may be
// lost or attributed to the next interval, which is fine for statistics.
class TopK {
 public:
  struct Config : ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(k, 10u, [](auto v) { return v < 1000; });
    CONFIG_HOT_UPDATED_ITEM(sample, 0.25);
    CONFIG_HOT_UPDATED_ITEM(threshold, 10000u);
    CONFIG_HOT_UPDATED_ITEM(interval, 60_s);
    // count-min sketch geometry, fixed at construction. memory = cms_width * cms_depth *
    // 4 bytes (1 MB with the defaults). width must be a power of two.
    CONFIG_ITEM(cms_width, 1u << 16, [](auto v) { return v >= 1024 && (v & (v - 1)) == 0; });
    CONFIG_ITEM(cms_depth, 4u, [](auto v) { return 1u <= v && v <= 8u; });
  };

  TopK() = default;
  explicit TopK(const Config &cfg)
      : width_(cfg.cms_width()),
        depth_(cfg.cms_depth()),
        table_(std::make_unique<std::atomic<uint32_t>[]>(size_t(width_) * depth_)) {
    k_ = cfg.k();
    sample_ = cfg.sample();
    candidateRawThreshold_ = candidateThreshold(cfg);
  }

  void add(ChainId chainId, const ChunkId &chunkId) {
    if (!k_.load(std::memory_order_relaxed) || table_ == nullptr) {
      return;
    }
    if (!folly::Random::randBool(std::min(sample_.load(std::memory_order_relaxed), 1.0))) {
      return;
    }
    auto key = makeRawKey(chainId, chunkId);
    auto view = std::string_view(key.data(), key.size());

    // add to the sketch: one relaxed fetch_add per row, entirely lock-free.
    const uint32_t mask = width_ - 1;
    uint32_t est = std::numeric_limits<uint32_t>::max();
    for (uint32_t d = 0; d < depth_; ++d) {
      auto idx = hash(view, d) & mask;
      auto prev = table_[size_t(d) * width_ + idx].fetch_add(1, std::memory_order_relaxed);
      est = std::min(est, prev + 1);
    }

    // the estimate only grows within an interval, so every key that becomes hot is
    // guaranteed to be observed crossing the threshold by one of its own adds.
    if (UNLIKELY(est >= candidateRawThreshold_.load(std::memory_order_relaxed))) {
      maybeAddCandidate(chainId, chunkId, view);
    }
  }

  // Returns the estimated read count of the chunk in the current interval (the sampled
  // CMS estimate scaled back by the sampling rate). The lookup is lock-free (relaxed
  // atomic loads only) and never contends with `add()`. Being a count-min sketch the
  // estimate never undercounts a sampled key; it may overcount on hash collisions,
  // bounded by the sketch width. Returns 0 if topk is disabled.
  size_t count(ChainId chainId, const ChunkId &chunkId) const {
    if (!k_.load(std::memory_order_relaxed) || table_ == nullptr) {
      return 0;
    }
    auto sample = std::min(sample_.load(std::memory_order_relaxed), 1.0);
    if (sample <= 0.0) {
      return 0;
    }
    auto key = makeRawKey(chainId, chunkId);
    auto raw = rawEstimate(std::string_view(key.data(), key.size()));
    return size_t(raw / sample);
  }

  // Called by CheckWorker every `interval`: logs the top-k hot chunks of the finished
  // interval, applies hot-updated config items, and resets the sketch for the next one.
  void log(const Config &cfg) {
    if (table_ != nullptr) {
      auto sample = std::min(sample_.load(std::memory_order_relaxed), 1.0);
      double scale = sample > 0.0 ? 1.0 / sample : 1.0;

      // re-estimate all candidates from the sketch and keep the top-k.
      std::vector<std::pair<std::string, size_t>> top;
      for (auto it = candidates_.cbegin(); it != candidates_.cend(); ++it) {
        auto raw = rawEstimate(it->second->rawKey);
        top.emplace_back(it->second->display, size_t(raw * scale));
      }
      std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
      if (auto k = k_.load(std::memory_order_relaxed); top.size() > k) {
        top.resize(k);
      }

      std::vector<std::string> filtered;
      for (const auto &[chunk, cnts] : top) {
        if ((filtered.size() < 10 && cnts > kMinLogCount) || cnts > cfg.threshold()) {
          filtered.push_back(fmt::format("{}: {}", chunk, cnts));
        }
      }
      if (!filtered.empty()) {
        auto msg = fmt::join(filtered.begin(), filtered.end(), ", ");
        XLOGF(INFO2, "topk chunks: {}", msg);
      }

      // reset the sketch for the next interval.
      for (size_t i = 0, n = size_t(width_) * depth_; i < n; ++i) {
        table_[i].store(0, std::memory_order_relaxed);
      }
    }

    // apply hot-updated config items and clear the candidates.
    k_ = cfg.k();
    sample_ = cfg.sample();
    candidateRawThreshold_ = candidateThreshold(cfg);
    candidates_.clear();
  }

 private:
  // raw key bytes: chain id (4 bytes) + chunk id bytes. built on the stack, no heap
  // allocation for ordinary chunk ids.
  using KeyBuf = folly::small_vector<char, 64>;

  static KeyBuf makeRawKey(ChainId chainId, const ChunkId &chunkId) {
    auto chain = chainId.toUnderType();
    const auto &chunk = chunkId.data();
    KeyBuf key(sizeof(chain) + chunk.size());
    std::memcpy(key.data(), &chain, sizeof(chain));
    std::memcpy(key.data() + sizeof(chain), chunk.data(), chunk.size());
    return key;
  }

  static uint32_t hash(std::string_view key, uint32_t seed) {
    uint32_t h = 0;
    MurmurHash3_x86_32(key.data(), key.size(), seed, &h);
    return h;
  }

  uint32_t rawEstimate(std::string_view key) const {
    const uint32_t mask = width_ - 1;
    uint32_t est = std::numeric_limits<uint32_t>::max();
    for (uint32_t d = 0; d < depth_; ++d) {
      auto idx = hash(key, d) & mask;
      est = std::min(est, table_[size_t(d) * width_ + idx].load(std::memory_order_relaxed));
    }
    return est;
  }

  // the minimum raw (sampled) count that makes a key worth logging: `log()` only prints
  // entries whose scaled count exceeds min(kMinLogCount, threshold).
  static uint32_t candidateThreshold(const Config &cfg) {
    double sample = std::clamp(cfg.sample(), 0.0, 1.0);
    double minLogged = std::min<double>(kMinLogCount, cfg.threshold());
    return std::max<uint32_t>(1, uint32_t(minLogged * sample));
  }

  void maybeAddCandidate(ChainId chainId, const ChunkId &chunkId, std::string_view rawKey) {
    // 64-bit fingerprint for deduplication; a collision only affects the periodic log.
    auto key64 = (uint64_t(hash(rawKey, kSeedHi)) << 32) | hash(rawKey, kSeedLo);
    if (candidates_.find(key64) != candidates_.cend()) {
      return;  // lock-free fast path: hot keys land here on every add after crossing.
    }
    if (candidates_.size() >= kMaxCandidates) {
      return;
    }
    auto candidate = std::make_shared<Candidate>();
    candidate->rawKey.assign(rawKey.begin(), rawKey.end());
    candidate->display = fmt::format("{}/{}", chainId, chunkId.toString());
    candidates_.insert(key64, std::move(candidate));
  }

  static constexpr size_t kMinLogCount = 5000;
  static constexpr size_t kMaxCandidates = 1024;
  static constexpr uint32_t kSeedHi = 0x9E3779B9;
  static constexpr uint32_t kSeedLo = 0x85EBCA6B;

  struct Candidate {
    std::string rawKey;   // to re-estimate from the sketch at log time.
    std::string display;  // human-readable "chain/chunk" for the log.
  };

  std::atomic<size_t> k_{0};
  std::atomic<double> sample_{0.0};
  std::atomic<uint32_t> candidateRawThreshold_{std::numeric_limits<uint32_t>::max()};
  uint32_t width_{0};
  uint32_t depth_{0};
  std::unique_ptr<std::atomic<uint32_t>[]> table_;  // cms_depth rows x cms_width counters.
  folly::ConcurrentHashMap<uint64_t, std::shared_ptr<const Candidate>> candidates_;
};

}  // namespace hf3fs::storage
