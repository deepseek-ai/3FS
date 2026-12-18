#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <fcntl.h>
#include <folly/Likely.h>
#include <folly/Overload.h>
#include <folly/Random.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/MurmurHash3.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "meta/store/DirEntry.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {

template <typename T>
inline InodeId getInodeId(T &&val) {
  return folly::variant_match(
      std::forward<T>(val),
      [](const Inode &inode) { return inode.id; },
      [](const DirEntry &entry) { return entry.id; },
      [](const InodeId &id) { return id; },
      [](const std::pair<InodeId, Acl> &cachedAcl) { return cachedAcl.first; });
}

template <typename T>
inline Acl getDirectoryAcl(T &&val) {
  return folly::variant_match(
      std::forward<T>(val),
      [](const Inode &inode) {
        assert(inode.isDirectory());
        return inode.acl;
      },
      [](const DirEntry &entry) {
        assert(entry.isDirectory() && entry.dirAcl.has_value());
        return *entry.dirAcl;
      },
      [](const std::pair<InodeId, Acl> &cachedAcl) { return cachedAcl.second; });
}

template <typename T>
inline InodeType getInodeType(T &&val) {
  return folly::variant_match(
      std::forward<T>(val),
      [](const Inode &inode) { return inode.getType(); },
      [](const DirEntry &entry) { return entry.type; },
      [](const std::pair<InodeId, Acl> &) { return InodeType::Directory; });
}

template <typename T>
inline Result<T> checkMetaFound(std::optional<T> val) {
  if (!val.has_value()) {
    return makeError(MetaCode::kNotFound);
  }
  return std::move(val.value());
}

// Lock-free top-k statistics based on a count-min sketch (CMS).
class TopK {
 public:
  explicit TopK(std::string name)
      : name_(std::move(name)) {}

  struct Config : ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(k, 10u, [](auto v) { return v < 1000; });
    CONFIG_HOT_UPDATED_ITEM(sample, 0.25);
    CONFIG_HOT_UPDATED_ITEM(threshold, 10000u);
    CONFIG_HOT_UPDATED_ITEM(interval, 5_s);
  };

  void add(InodeId inodeId, uint32_t cnts) {
    if (cnts == 0 || !k_.load(std::memory_order_relaxed)) {
      return;
    }
    auto *table = table_.load(std::memory_order_acquire);
    if (table == nullptr) {
      return;
    }
    auto sample = std::clamp(sample_.load(std::memory_order_relaxed), 0.0, 1.0);
    if (sample <= 0.0 || (sample < 1.0 && !folly::Random::randBool(sample))) {
      return;
    }

    const uint64_t rawKey = inodeId.u64();
    const uint32_t mask = kCmsWidth - 1;
    uint32_t est = std::numeric_limits<uint32_t>::max();
    for (uint32_t d = 0; d < kCmsDepth; ++d) {
      auto idx = hash(rawKey, d) & mask;
      auto prev = table[size_t(d) * kCmsWidth + idx].fetch_add(cnts, std::memory_order_relaxed);
      est = std::min(est, prev + cnts);
    }
    if (UNLIKELY(est >= candidateRawThreshold_.load(std::memory_order_relaxed))) {
      maybeAddCandidate(rawKey);
    }
  }

  size_t count(InodeId inodeId) const {
    if (!k_.load(std::memory_order_relaxed)) {
      return 0;
    }
    auto *table = table_.load(std::memory_order_acquire);
    if (table == nullptr) {
      return 0;
    }
    auto sample = std::clamp(sample_.load(std::memory_order_relaxed), 0.0, 1.0);
    if (sample <= 0.0) {
      return 0;
    }
    return size_t(rawEstimate(table, inodeId.u64()) / sample);
  }

  std::vector<std::pair<InodeId, size_t>> collectAndReset(const Config &cfg) {
    std::vector<std::pair<InodeId, size_t>> top;
    const auto previousK = k_.load(std::memory_order_relaxed);
    const auto previousSample = std::clamp(sample_.load(std::memory_order_relaxed), 0.0, 1.0);
    auto *table = table_.load(std::memory_order_acquire);

    if (table != nullptr && previousK > 0 && previousSample > 0.0) {
      const double scale = 1.0 / previousSample;
      for (auto it = candidates_.cbegin(); it != candidates_.cend(); ++it) {
        auto raw = rawEstimate(table, it->first);
        if (raw > 0) {
          top.emplace_back(InodeId(it->first), size_t(raw * scale));
        }
      }
      std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
      if (top.size() > previousK) {
        top.resize(previousK);
      }
    }

    if (table != nullptr) {
      for (size_t i = 0, n = size_t(kCmsWidth) * kCmsDepth; i < n; ++i) {
        table[i].store(0, std::memory_order_relaxed);
      }
      candidates_.clear();
    }

    const auto nextK = cfg.k();
    if (nextK > 0 && table == nullptr) {
      tableOwned_ = std::make_unique<std::atomic<uint32_t>[]>(size_t(kCmsWidth) * kCmsDepth);
      table_.store(tableOwned_.get(), std::memory_order_release);
    }
    sample_.store(cfg.sample(), std::memory_order_relaxed);
    candidateRawThreshold_.store(candidateThreshold(cfg), std::memory_order_relaxed);
    k_.store(nextK, std::memory_order_release);
    return top;
  }

  void log(const Config &cfg) {
    const auto threshold = cfg.threshold();
    auto top = collectAndReset(cfg);
    std::vector<std::string> filtered;
    for (const auto &[inodeId, cnts] : top) {
      if ((filtered.size() < 10 && cnts > kMinLogCount) || cnts > threshold) {
        filtered.push_back(fmt::format("{}: {}", inodeId, cnts));
      }
    }
    if (!filtered.empty()) {
      auto msg = fmt::join(filtered.begin(), filtered.end(), ", ");
      XLOGF(INFO, "topk {}: {}", name_, msg);
    }
  }

  static TopK &inodes() {
    static TopK inodes("inodes");
    return inodes;
  }

  static TopK &entries() {
    static TopK entries("entries");
    return entries;
  }

 private:
  static constexpr uint32_t kCmsWidth = 1u << 16;
  static constexpr uint32_t kCmsDepth = 4u;
  static constexpr size_t kMinLogCount = 5000;
  static constexpr size_t kMaxCandidates = 1024;

  static uint32_t hash(uint64_t key, uint32_t seed) {
    uint32_t h = 0;
    MurmurHash3_x86_32(&key, sizeof(key), seed, &h);
    return h;
  }

  static uint32_t rawEstimate(const std::atomic<uint32_t> *table, uint64_t key) {
    const uint32_t mask = kCmsWidth - 1;
    uint32_t est = std::numeric_limits<uint32_t>::max();
    for (uint32_t d = 0; d < kCmsDepth; ++d) {
      auto idx = hash(key, d) & mask;
      est = std::min(est, table[size_t(d) * kCmsWidth + idx].load(std::memory_order_relaxed));
    }
    return est;
  }

  static uint32_t candidateThreshold(const Config &cfg) {
    double sample = std::clamp(cfg.sample(), 0.0, 1.0);
    double minLogged = std::min<double>(kMinLogCount, cfg.threshold());
    return std::max<uint32_t>(1, uint32_t(minLogged * sample));
  }

  void maybeAddCandidate(uint64_t rawKey) {
    if (candidates_.find(rawKey) != candidates_.cend()) {
      return;
    }
    if (candidates_.size() >= kMaxCandidates) {
      return;
    }
    candidates_.insert(rawKey, 1);
  }

  std::string name_;
  std::atomic<size_t> k_{0};
  std::atomic<double> sample_{0.0};
  std::atomic<uint32_t> candidateRawThreshold_{std::numeric_limits<uint32_t>::max()};
  std::unique_ptr<std::atomic<uint32_t>[]> tableOwned_;
  std::atomic<std::atomic<uint32_t> *> table_{nullptr};
  folly::ConcurrentHashMap<uint64_t, uint8_t> candidates_;
};

inline bool isFirstMeta(hf3fs::client::ICommonMgmtdClient &mgmtd, flat::NodeId nodeId) {
  auto routing = mgmtd.getRoutingInfo();
  if (!routing) {
    return false;
  }
  auto nodes = routing->getNodeBy(flat::selectNodeByType(flat::NodeType::META) && flat::selectActiveNode());
  auto first =
      std::min_element(nodes.begin(), nodes.end(), [](auto &a, auto &b) { return a.app.nodeId < b.app.nodeId; });
  return first != nodes.end() && first->app.nodeId == nodeId;
}

}  // namespace hf3fs::meta::server
