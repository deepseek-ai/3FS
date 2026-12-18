#include "fbs/meta/Utils.h"

#include <deque>
#include <folly/container/F14Map.h>
#include <mutex>

namespace hf3fs::meta {

// Process-wide intern table of the series. Leaked, so that it outlives every
// guard and collection, including those during static destruction.
class OperationRecorder::Registry {
 public:
  static Registry &instance() {
    static auto &registry = *new Registry;
    return registry;
  }

  const Series &intern(std::string_view op, std::string_view outcome) {
    auto lock = std::unique_lock(mutex_);
    auto [it, inserted] = ids_.try_emplace({std::string(op), std::string(outcome)}, uint32_t(series_.size()));
    if (inserted) {
      monitor::TagSet tags{{monitor::TagKey::kInstance, std::string(op)}};
      if (!outcome.empty()) tags.addTag(monitor::TagKey::kTag, outcome);
      series_.push_back(Series{it->second, std::string(op), std::move(tags)});
    }
    return series_[it->second];
  }

  // instance=op, uid[, tag=outcome]
  static monitor::TagSet seriesUserTags(monitor::KeyedCountRecorder::Key key) {
    auto tags = instance().tags(uint32_t(key >> 32));
    tags.addTag(monitor::TagKey::kUid, uidTag(key));
    return tags;
  }

  // instance=op, uid, statusCode[, tag=outcome]
  static monitor::TagSet failedUserTags(monitor::KeyedCountRecorder::Key key) {
    auto high = uint32_t(key >> 32);
    auto tags = instance().tags(high >> 16);
    tags.addTag(monitor::TagKey::kUid, uidTag(key));
    tags.addTag(monitor::TagKey::kStatusCode, StatusCode::toString(status_code_t(high)));
    return tags;
  }

  // tag=code, uid
  static monitor::TagSet codeUserTags(monitor::KeyedCountRecorder::Key key) {
    return {{monitor::TagKey::kTag, folly::to<std::string>(status_code_t(key >> 32))},
            {monitor::TagKey::kUid, uidTag(key)}};
  }

  // Per-thread pointers into the registry, freed when the thread exits.
  // Bounded like the registry; they hold no per-user state.
  struct ThreadCache {
    ~ThreadCache() { destroyed = true; }
    folly::F14FastMap<std::string, folly::F14FastMap<std::string, const Series *>> byOp;
    // Trivially destructible: still readable once the cache is gone.
    static inline thread_local bool destroyed = false;
  };

 private:
  monitor::TagSet tags(uint32_t id) {
    auto lock = std::unique_lock(mutex_);
    return series_[id].tags;
  }

  static std::string uidTag(monitor::KeyedCountRecorder::Key key) {
    return folly::to<std::string>(int32_t(uint32_t(key)));
  }

  using Key = std::pair<std::string, std::string>;
  std::mutex mutex_;
  folly::F14FastMap<Key, uint32_t, folly::hasher<Key>> ids_;
  std::deque<Series> series_;  // indexed by id; stable addresses
};

const OperationRecorder::Series &OperationRecorder::series(std::string_view op, std::string_view outcome) const {
  using ThreadCache = Registry::ThreadCache;
  auto &registry = Registry::instance();
  // Also for a guard ending during thread exit, after the cache is gone.
  if (!perThread_ || ThreadCache::destroyed) return registry.intern(op, outcome);
  thread_local ThreadCache cache;
  auto byOp = cache.byOp.find(op);
  if (byOp == cache.byOp.end()) byOp = cache.byOp.try_emplace(std::string(op)).first;
  auto it = byOp->second.find(outcome);
  if (it == byOp->second.end())
    it = byOp->second.try_emplace(std::string(outcome), &registry.intern(op, outcome)).first;
  return *it->second;
}

OperationRecorder::OperationRecorder(std::string_view prefix, bool perThread)
    : perThread_(perThread),
      total_(fmt::format("{}_total", prefix), &Registry::seriesUserTags, perThread),
      failed_(fmt::format("{}_failed", prefix), &Registry::failedUserTags, perThread),
      running_(fmt::format("{}_running", prefix), false),
      code_(fmt::format("{}_code", prefix), &Registry::codeUserTags, perThread),
      latency_(fmt::format("{}_latency", prefix)),
      retry_(fmt::format("{}_retry", prefix)),
      idempotent_(fmt::format("{}_idempotent", prefix)),
      duplicate_(fmt::format("{}_duplicate", prefix)) {}

}  // namespace hf3fs::meta
