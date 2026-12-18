#pragma once

#include <atomic>
#include <folly/Likely.h>
#include <folly/hash/Hash.h>
#include <folly/sorted_vector_types.h>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include "common/monitor/MetricTags.h"
#include "common/serde/Serde.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::monitor {

class TagSet {
 public:
  using Map = folly::sorted_vector_map<std::string, std::string>;
  using ConstIterator = Map::const_iterator;

  TagSet() = default;
  using Tag = std::pair<TagKey, std::string>;

  TagSet(std::initializer_list<Tag> init) {
    tag_set_.reserve(init.size());
    for (const auto &[key, value] : init) tag_set_.emplace(checkedTagName(key), value);
  }
  TagSet(const TagSet &other)
      : cachedHash_(other.cachedHash_.load(std::memory_order_relaxed)),
        tag_set_(other.tag_set_) {}
  TagSet(TagSet &&other) noexcept
      : cachedHash_(other.cachedHash_.load(std::memory_order_relaxed)),
        tag_set_(std::move(other.tag_set_)) {
    // The moved-from map is left empty; drop its now-stale cached hash.
    other.invalidateHash();
  }
  TagSet &operator=(const TagSet &other) {
    if (this != std::addressof(other)) {
      tag_set_ = other.tag_set_;
      cachedHash_.store(other.cachedHash_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    return *this;
  }
  TagSet &operator=(TagSet &&other) noexcept {
    if (this != std::addressof(other)) {
      cachedHash_.store(other.cachedHash_.load(std::memory_order_relaxed), std::memory_order_relaxed);
      tag_set_ = std::move(other.tag_set_);
      // The moved-from map is left empty; drop its now-stale cached hash.
      other.invalidateHash();
    }
    return *this;
  }

  void addTag(TagKey key, std::string_view tagValue) {
    tag_set_.emplace(checkedTagName(key), std::string(tagValue));
    invalidateHash();
  }

  static TagSet create(TagKey key, std::string_view tagValue) {
    TagSet ts;
    ts.addTag(key, tagValue);
    return ts;
  }

  TagSet newTagSet(TagKey key, std::string_view tagValue) const {
    TagSet newTagSet(*this);
    newTagSet.addTag(key, tagValue);
    return newTagSet;
  }

  std::map<String, String> asMap() const { return {begin(), end()}; }

  size_t size() const { return tag_set_.size(); }

  // Read-only iteration keeps string keys private; mutation uses TagKey only.
  ConstIterator begin() const { return tag_set_.begin(); }
  ConstIterator end() const { return tag_set_.end(); }

  ConstIterator cbegin() const { return tag_set_.cbegin(); }
  ConstIterator cend() const { return tag_set_.cend(); }

  ConstIterator find(const std::string &key) const { return tag_set_.find(key); }

  bool contains(const std::string &key) const { return tag_set_.find(key) != tag_set_.end(); }
  std::string &operator[](TagKey key) {
    invalidateHash();
    return tag_set_[checkedTagName(key)];
  }

  void merge(const TagSet &other) {
    if (this == &other) return;
    for (const auto &tag : other) tag_set_.emplace(tag.first, tag.second);
    invalidateHash();
  }

  void traverseTags(std::function<void(const std::string &, const std::string &)> fn) const {
    for (auto &tag : tag_set_) {
      fn(tag.first, tag.second);
    }
  }

  friend bool operator==(const TagSet &a, const TagSet &b) { return a.tag_set_ == b.tag_set_; }

  // Hashing a TagSet (e.g. on every `Recorder::addSample(val, tag)` lookup) is hot: it hashes all
  // tag strings. TagSets are typically built once and reused many times, so cache the hash.
  // The cache is invalidated by mutations through the public API. Caveat: mutations that bypass it
  // (e.g. serde deserialization into an already-hashed TagSet) would leave a stale hash; serde
  // targets are freshly constructed in practice.
  size_t hash() const {
    auto h = cachedHash_.load(std::memory_order_relaxed);
    if (UNLIKELY(h == 0)) {
      h = folly::hash::hash_range(tag_set_.cbegin(), tag_set_.cend());
      h += (h == 0);  // reserve 0 as "not computed"
      cachedHash_.store(h, std::memory_order_relaxed);
    }
    return h;
  }

 private:
  static std::string checkedTagName(TagKey key) {
    auto name = tagName(key);
    // DFATAL does not terminate non-debug builds. Never store its empty fallback
    // as a key: reporters other than ClickHouse may not filter empty names.
    if (name.empty()) throw std::invalid_argument("Invalid metric TagKey");
    return std::string(name);
  }

  void invalidateHash() { cachedHash_.store(0, std::memory_order_relaxed); }

  mutable std::atomic<size_t> cachedHash_{0};
  // Keep the existing wire field and string map, without exposing mutable keys.
  Map tag_set_;
  friend struct ::hf3fs::refl::Helper;
  REFL_ADD((::hf3fs::serde::FieldInfo<"tag_set", &TagSet::tag_set_>{}));
};

inline TagSet instanceTagSet(std::string instance) { return {{TagKey::kInstance, std::move(instance)}}; }

inline TagSet instanceTagSet(std::string instance, std::string tag) {
  return {{TagKey::kInstance, std::move(instance)}, {TagKey::kTag, std::move(tag)}};
}

inline TagSet threadTagSet(const std::string_view &threadName) { return {{TagKey::kThread, std::string(threadName)}}; }

struct Distribution {
  constexpr static auto kTypeNameForSerde = "dist";

  SERDE_STRUCT_FIELD(cnt, double{});
  SERDE_STRUCT_FIELD(sum, double{});
  SERDE_STRUCT_FIELD(min, double{});
  SERDE_STRUCT_FIELD(max, double{});
  SERDE_STRUCT_FIELD(p50, double{});
  SERDE_STRUCT_FIELD(p90, double{});
  SERDE_STRUCT_FIELD(p95, double{});
  SERDE_STRUCT_FIELD(p99, double{});

 public:
  double mean() const { return cnt == 0.0 ? 0.0 : sum / cnt; }
};

struct Sample {
  SERDE_STRUCT_FIELD(name, std::string{});
  SERDE_STRUCT_FIELD(tags, TagSet{});
  SERDE_STRUCT_FIELD(timestamp, UtcTime{});
  SERDE_STRUCT_FIELD(value, (std::variant<int64_t, Distribution>{}));

 public:
  bool isNumber() const { return std::holds_alternative<int64_t>(value); }
  int64_t number() const { return std::get<int64_t>(value); }

  bool isDistribution() const { return std::holds_alternative<Distribution>(value); }
  Distribution &dist() { return std::get<Distribution>(value); }
  const Distribution &dist() const { return std::get<Distribution>(value); }
};

}  // namespace hf3fs::monitor

template <>
struct std::hash<hf3fs::monitor::TagSet> {
  std::size_t operator()(const hf3fs::monitor::TagSet &tag_set) const { return tag_set.hash(); }
};
